#include "../../../../../src/print_internal.h"

#include <huxerui/android/platform_registry.h>

#include <algorithm>
#include <chrono>

namespace huxerui::print::detail {
namespace {

constexpr char window_module[] = "huxerui.print.android.window";
constexpr char app_module[] = "huxerui.print.android.app";
constexpr int raster_pages_format = 3;
using Payload = PlatformPayload;
using Reply = PrintResult<Payload>;
using Outcome = PrintResult<Submission>;

struct ChannelLifetime {
  PlatformChannel channel;
  ~ChannelLifetime() { channel.Close(); }
};

Task<Reply> Invoke(PlatformChannel channel, std::string method, Payload args = {}) {
  co_return co_await AwaitCallback<Reply>(
      [channel, method = std::move(method), args = std::move(args)](
          CallbackCompletion<Reply> completion) -> std::function<void()> {
    if (!channel.IsOpen()) {
      completion.Complete(Failure<Payload>(PrintErrorCode::Unavailable, "The Android print attachment is unavailable"));
      return {};
    }
    const auto request = channel.Invoke(method, args, [completion](PlatformResult<Payload> result) {
      if (auto error = std::get_if<PlatformError>(&result)) {
        const auto code = error->code == "print/document" ? PrintErrorCode::InvalidDocument
            : error->code == "print/range" ? PrintErrorCode::InvalidPageRange
            : error->code == "print/unavailable" ? PrintErrorCode::Unavailable : PrintErrorCode::PlatformFailure;
        completion.Complete(Failure<Payload>(code, error->message));
      } else {
        completion.Complete(Reply::Success(std::get<Payload>(std::move(result))));
      }
    });
    return [channel, request] { (void)channel.Cancel(request); };
  });
}

Payload Request(Document& document) {
  Payload::List pages;
  for (const auto& range : document.options.pages) {
    constexpr auto limit = static_cast<std::size_t>(INT32_MAX);
    pages.emplace_back(static_cast<std::int64_t>(std::min(limit, range.first)));
    pages.emplace_back(static_cast<std::int64_t>(std::min(limit, range.last)));
  }
  const auto& settings = document.options.settings;
  const auto margins = settings.margins.value_or(Margins{});
  Payload::Object args{{"title", document.options.title},
      {"actual", document.options.scaling == Scaling::ActualSize},
      {"pages", Payload(std::move(pages))}, {"left", margins.left}, {"top", margins.top},
      {"right", margins.right}, {"bottom", margins.bottom}};
  if (auto* raster = std::get_if<RasterPages>(&document.source)) {
    Payload::List ends;
    for (const auto end : raster->page_ends) {
      ends.emplace_back(static_cast<std::int64_t>(end));
    }
    args.emplace("format", raster_pages_format);
    args.emplace("rasterPageEnds", Payload(std::move(ends)));
    args.emplace("rasterWidth", raster->target.width);
    args.emplace("rasterHeight", raster->target.height);
    args.emplace("source", Payload(BufferReference(*raster->bytes, raster->bytes)));
    raster->bytes.reset();
    if (!settings.paper_size) {
      args.emplace("width", std::min(raster->target.width, raster->target.height));
      args.emplace("height", std::max(raster->target.width, raster->target.height));
    }
  } else {
    auto& file = std::get<FileSnapshot>(document.source);
    args.emplace("format", static_cast<int>(file.format));
    if (file.format != FileFormat::Pdf) {
      const auto dpi = ImageDpi(file);
      args.emplace("dpiX", dpi.width);
      args.emplace("dpiY", dpi.height);
    }
    args.emplace("source", Payload(BufferReference(*file.bytes, file.bytes)));
    file.bytes.reset();
  }
  if (settings.paper_size) {
    args.emplace("width", settings.paper_size->width);
    args.emplace("height", settings.paper_size->height);
  }
  if (settings.orientation) args.emplace("landscape", *settings.orientation == Orientation::Landscape);
  if (settings.duplex) args.emplace("duplex", static_cast<int>(*settings.duplex));
  if (settings.color) args.emplace("color", *settings.color == ColorMode::Color);
  return Payload(std::move(args));
}

Task<PrintResult<JobStatus>> QueryJobStatus(std::string id) {
  ChannelLifetime app{OpenPlatformModule<PlatformChannel>(app_module)};
  auto result = co_await Invoke(app.channel, "query", Payload(std::move(id)));
  if (!result.Succeeded()) {
    co_return PrintResult<JobStatus>::Failure(std::move(result).Error());
  }
  const auto& status = result.Value().AsString();
  const auto state = status == "pending" ? JobStatus::Pending : status == "queued" ? JobStatus::Queued
      : status == "printing" ? JobStatus::Printing : status == "blocked" ? JobStatus::Blocked
      : status == "completed" ? JobStatus::Completed : status == "cancelled" ? JobStatus::Cancelled
      : status == "failed" ? JobStatus::Failed : JobStatus::Unknown;
  co_return PrintResult<JobStatus>::Success(state);
}

Task<PrintResult<void>> CancelJob(std::string id) {
  ChannelLifetime app{OpenPlatformModule<PlatformChannel>(app_module)};
  auto result = co_await Invoke(app.channel, "cancel", Payload(std::move(id)));
  co_return result.Succeeded() ? PrintResult<void>::Success()
      : PrintResult<void>::Failure(std::move(result).Error());
}

Task<Outcome> Print(WindowHandle owner, Document document) {
  if (!std::holds_alternative<FileSnapshot>(document.source)) {
    const auto geometry = RequestedGeometry(document.options.settings);
    if (!geometry.Succeeded()) {
      co_return Outcome::Failure(geometry.Error());
    }
    auto prepared = co_await PrepareRasterPages(document, geometry.Value());
    if (!prepared.Succeeded()) {
      co_return Outcome::Failure(std::move(prepared).Error());
    }
    if (!owner.IsOpen()) {
      co_return Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed");
    }
  }
  ChannelLifetime window{OpenPlatformModule<PlatformChannel>(window_module)};
  auto request = Request(document);
  auto started = co_await Invoke(window.channel, "start", std::move(request));
  if (!started.Succeeded()) {
    co_return Outcome::Failure(std::move(started).Error());
  }
  const std::string id(started.Value().AsString());
  const auto job = [&] {
    return Access::MakeJob([id] { return QueryJobStatus(id); }, [id] { return CancelJob(id); });
  };
  while (owner.IsOpen() && window.channel.IsOpen()) {
    auto result = co_await Invoke(window.channel, "poll");
    if (!result.Succeeded()) {
      co_return Outcome::Failure(std::move(result).Error());
    }
    const auto& fields = result.Value().AsObject();
    const auto phase = fields.at("phase").AsString();
    if (phase == "accepted") {
      co_return Outcome::Success({SubmissionOutcome::Accepted, job()});
    } else if (phase == "cancelled") {
      co_return Outcome::Success({SubmissionOutcome::Cancelled, {}});
    } else if (phase == "unknown") {
      co_return Outcome::Success({SubmissionOutcome::Unknown, job()});
    }
    co_await Delay(std::chrono::milliseconds(50));
  }
  co_return Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed");
}

class AndroidBackend final : public Backend {
public:
  void Register(ApplicationContext& context) override {
    context.RegisterPlatformModule<PlatformChannel>(window_module,
        android::JavaWindowPlatformModuleFactory<PlatformChannel>{
            .class_name = "org.huxerui.lib.print.PrintModule$WindowFactory",
            .create = [](PlatformChannel channel) { return channel; }});
    android::JavaPlatformModuleFactory<PlatformChannel> factory;
    factory.class_name = "org.huxerui.lib.print.PrintModule$AppFactory";
    factory.create = [](PlatformChannel channel) { return channel; };
    context.RegisterPlatformModule<PlatformChannel>(app_module, std::move(factory));
  }

  PrintCapabilities Capabilities() const override {
    return {.can_show_dialog = true};
  }

  Task<Outcome> ShowAsync(WindowHandle owner, Document document) override {
    co_return co_await Print(std::move(owner), std::move(document));
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<AndroidBackend>();
}

} // namespace huxerui::print::detail
