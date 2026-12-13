#include "print_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <utility>

namespace huxerui::print {

struct Printer::Impl {
  std::weak_ptr<const void> owner;
  std::string id;
  std::string name;
};

struct PrintJob::Impl {
  std::function<Task<PrintResult<JobStatus>>()> query;
  std::function<Task<PrintResult<void>>()> cancel;
};

namespace {

using detail::BitmapSource;
using detail::Document;
using detail::Failure;
using detail::FileFormat;
using detail::FileSnapshot;

constexpr std::size_t maximum_source_bytes = 256 * 1024 * 1024;
constexpr std::size_t source_read_size = 256 * 1024;

bool ValidSize(Size size) {
  return std::isfinite(size.width) && std::isfinite(size.height) && size.width > 0 && size.height > 0;
}

bool ValidMargin(float value) {
  return std::isfinite(value) && value >= 0;
}

PrintResult<void> ValidateOptions(const PrintOptions& options) {
  const auto& settings = options.settings;
  if ((settings.paper_size && (!ValidSize(*settings.paper_size) ||
                               settings.paper_size->width > settings.paper_size->height)) ||
      (settings.orientation && *settings.orientation != Orientation::Portrait &&
       *settings.orientation != Orientation::Landscape) ||
      (settings.copies && (*settings.copies == 0 ||
                           *settings.copies > static_cast<std::size_t>(INT32_MAX))) ||
      (settings.duplex && *settings.duplex != Duplex::Simplex &&
       *settings.duplex != Duplex::LongEdge && *settings.duplex != Duplex::ShortEdge) ||
      (settings.color && *settings.color != ColorMode::Color && *settings.color != ColorMode::Grayscale)) {
    return Failure<void>(PrintErrorCode::InvalidSettings, "Invalid destination settings");
  }
  if (settings.margins) {
    const auto& margins = *settings.margins;
    if (!ValidMargin(margins.top) || !ValidMargin(margins.right) ||
        !ValidMargin(margins.bottom) || !ValidMargin(margins.left)) {
      return Failure<void>(PrintErrorCode::InvalidSettings, "Print margins must be finite and nonnegative");
    }
  }
  for (const auto& range : options.pages) {
    if (range.first == 0 || range.last < range.first) {
      return Failure<void>(PrintErrorCode::InvalidPageRange, "Print page ranges are inclusive and one-based");
    }
  }
  if (options.title.find('\0') != std::string::npos) {
    return Failure<void>(PrintErrorCode::InvalidSettings, "The print title contains a null character");
  }
  if (options.scaling != Scaling::Fit && options.scaling != Scaling::ActualSize) {
    return Failure<void>(PrintErrorCode::InvalidSettings, "Invalid file scaling mode");
  }
  return PrintResult<void>::Success();
}

std::optional<FileFormat> DetectFormat(const Bytes& bytes) {
  if (bytes.empty()) {
    return {};
  }
  const std::string_view data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  if (data.starts_with("\x89PNG\r\n\x1a\n")) {
    return FileFormat::Png;
  }
  if (data.starts_with("\xff\xd8\xff")) {
    return FileFormat::Jpeg;
  }
  if (data.substr(0, 1024).find("%PDF-") != std::string_view::npos) {
    return FileFormat::Pdf;
  }
  return {};
}

template <class Source>
Task<PrintResult<Document>> MakeDocument(Source source, PrintOptions options) {
  if (options.title.empty()) {
    options.title = source.Name();
  }
  auto opened = co_await source.OpenReadAsync();
  if (!opened.Succeeded()) {
    co_return PrintResult<Document>::Failure(
        {PrintErrorCode::ReadFailed, "Could not open the print source", std::move(opened).Error()});
  }
  auto reader = std::move(opened).Value();
  auto bytes = std::make_shared<Bytes>();
  for (;;) {
    auto next = co_await reader.ReadAsync(source_read_size);
    if (!next.Succeeded()) {
      co_return PrintResult<Document>::Failure(
          {PrintErrorCode::ReadFailed, "Could not read the print source", std::move(next).Error()});
    }
    const auto& chunk = next.Value();
    if (chunk.empty()) {
      break;
    }
    if (chunk.size() > maximum_source_bytes - bytes->size()) {
      co_return PrintResult<Document>::Failure({PrintErrorCode::ReadFailed, "The print source is too large",
          IoError{IoErrorCode::TooLarge, "Print sources are limited to 256 MiB"}});
    }
    bytes->insert(bytes->end(), chunk.begin(), chunk.end());
  }
  if (bytes->empty()) {
    co_return Failure<Document>(PrintErrorCode::InvalidDocument, "The print source is empty");
  }
  const auto format = DetectFormat(*bytes);
  if (!format) {
    co_return Failure<Document>(PrintErrorCode::UnsupportedFormat, "Expected a PDF, PNG, or JPEG file");
  }
  co_return PrintResult<Document>::Success({std::move(options), FileSnapshot{std::move(bytes), *format}, {}});
}

Task<PrintResult<Document>> MakeDocument(PrintableDocument source, PrintOptions options) {
  if (!source.paginate) {
    co_return Failure<Document>(PrintErrorCode::InvalidDocument, "A printable document requires a paginator");
  }
  if (options.scaling != Scaling::Fit) {
    co_return Failure<Document>(PrintErrorCode::InvalidSettings, "Application-drawn pages use the resolved paper geometry");
  }
  co_return PrintResult<Document>::Success({std::move(options), std::move(source), {}});
}

Task<PrintResult<Document>> MakeDocument(BitmapSource source, PrintOptions options) {
  if (!source.bitmap.HasValue()) {
    co_return Failure<Document>(PrintErrorCode::InvalidDocument, "The print bitmap has no pixels");
  }
  if (source.physical_size && !ValidSize(*source.physical_size)) {
    co_return Failure<Document>(PrintErrorCode::InvalidSettings, "The bitmap physical size must be finite and positive");
  }
  if (!source.physical_size && options.scaling == Scaling::ActualSize) {
    co_return Failure<Document>(PrintErrorCode::InvalidSettings, "Actual-size bitmap printing requires a positive physical size");
  }
  co_return PrintResult<Document>::Success({std::move(options), std::move(source), {}});
}

template <class T>
Task<PrintResult<T>> RunJob(std::function<Task<PrintResult<T>>()> operation) {
  if (!operation) {
    co_return Failure<T>(PrintErrorCode::Unsupported, "This print job does not provide the requested operation");
  }
  co_return co_await operation();
}

} // namespace

Printer::Printer(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}

std::string Printer::Name() const {
  return impl_ ? impl_->name : std::string{};
}

PrintJob::PrintJob(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}

bool PrintJob::CanQueryStatus() const noexcept {
  return impl_ && static_cast<bool>(impl_->query);
}

Task<PrintResult<JobStatus>> PrintJob::QueryStatusAsync() const {
  return RunJob<JobStatus>(CanQueryStatus() ? impl_->query : nullptr);
}

bool PrintJob::CanCancel() const noexcept {
  return impl_ && static_cast<bool>(impl_->cancel);
}

Task<PrintResult<void>> PrintJob::CancelAsync() const {
  return RunJob<void>(CanCancel() ? impl_->cancel : nullptr);
}

namespace detail {

Printer Access::MakePrinter(std::shared_ptr<const void> owner, std::string id, std::string name) {
  return Printer(std::make_shared<const Printer::Impl>(
      Printer::Impl{std::move(owner), std::move(id), std::move(name)}));
}

std::optional<std::string> Access::PrinterId(const Printer& printer, const void* owner) {
  if (!printer.impl_ || printer.impl_->owner.lock().get() != owner) {
    return {};
  }
  return printer.impl_->id;
}

PrintJob Access::MakeJob(std::function<Task<PrintResult<JobStatus>>()> query,
                         std::function<Task<PrintResult<void>>()> cancel) {
  return PrintJob(std::make_shared<const PrintJob::Impl>(PrintJob::Impl{std::move(query), std::move(cancel)}));
}

void Backend::Register(ApplicationContext&) {}

PrintCapabilities Backend::Capabilities() const {
  return {};
}

Task<PrintResult<std::vector<Printer>>> Backend::EnumerateAsync() {
  co_return Failure<std::vector<Printer>>(PrintErrorCode::Unsupported, "Printer enumeration is unavailable");
}

Task<PrintResult<std::optional<Printer>>> Backend::PickAsync(WindowHandle) {
  co_return Failure<std::optional<Printer>>(PrintErrorCode::Unsupported, "A printer picker is unavailable");
}

Task<PrintResult<PrinterCapabilities>> Backend::QueryAsync(std::string) {
  co_return Failure<PrinterCapabilities>(PrintErrorCode::Unsupported, "Printer capability information is unavailable");
}

Task<PrintResult<Submission>> Backend::ShowAsync(WindowHandle, Document) {
  co_return Failure<Submission>(PrintErrorCode::Unsupported, "System printing is unavailable");
}

Task<PrintResult<Submission>> Backend::SubmitAsync(std::string, Document) {
  co_return Failure<Submission>(PrintErrorCode::Unsupported, "Direct printing is unavailable");
}

Printer Backend::MakePrinter(std::string id, std::string name) const {
  return Access::MakePrinter(identity_, std::move(id), std::move(name));
}

std::optional<std::string> Backend::PrinterId(const Printer& printer) const {
  return Access::PrinterId(printer, identity_.get());
}

PrintResult<PageGeometry> ResolveGeometry(Size paper_size, Rect imageable_area, Orientation orientation,
                                          const std::optional<Margins>& margins) {
  if (!ValidSize(paper_size) || !std::isfinite(imageable_area.x) || !std::isfinite(imageable_area.y) ||
      !std::isfinite(imageable_area.width) || !std::isfinite(imageable_area.height)) {
    return Failure<PageGeometry>(PrintErrorCode::InvalidSettings, "The destination supplied invalid page geometry");
  }
  const auto inset = margins.value_or(Margins{});
  const Rect content{inset.left, inset.top,
      paper_size.width - inset.left - inset.right, paper_size.height - inset.top - inset.bottom};
  const Rect area = content.Intersection(imageable_area);
  if (content.IsEmpty() || imageable_area.IsEmpty() || area.IsEmpty()) {
    return Failure<PageGeometry>(PrintErrorCode::InvalidSettings, "The page has no printable area");
  }
  return PrintResult<PageGeometry>::Success({paper_size, area, orientation});
}

PrintResult<PageGeometry> RequestedGeometry(const PrintSettings& settings) {
  auto paper = settings.paper_size.value_or(Size{595.28F, 841.89F});
  const auto orientation = settings.orientation.value_or(Orientation::Portrait);
  if (orientation == Orientation::Landscape) {
    std::swap(paper.width, paper.height);
  }
  return ResolveGeometry(paper, {0, 0, paper.width, paper.height}, orientation, settings.margins);
}

PrintResult<std::vector<std::size_t>> SelectPages(std::size_t page_count, std::vector<PageRange> ranges) {
  if (page_count == 0) {
    return Failure<std::vector<std::size_t>>(PrintErrorCode::InvalidDocument, "The print document has no pages");
  }
  if (page_count > static_cast<std::size_t>(INT32_MAX)) {
    return Failure<std::vector<std::size_t>>(PrintErrorCode::InvalidDocument, "The document contains too many pages");
  }
  if (ranges.empty()) {
    ranges.push_back({1, page_count});
  }
  std::ranges::sort(ranges, {}, &PageRange::first);
  std::vector<std::size_t> result;
  std::size_t previous = 0;
  for (const auto& range : ranges) {
    if (range.first == 0 || range.last < range.first || range.last > page_count) {
      return Failure<std::vector<std::size_t>>(PrintErrorCode::InvalidPageRange,
          "A selected page is outside the document's final page range");
    }
    for (auto page = std::max(range.first, previous + 1); page <= range.last; ++page) {
      result.push_back(page);
    }
    previous = std::max(previous, range.last);
  }
  return PrintResult<std::vector<std::size_t>>::Success(std::move(result));
}

Rect PlacePage(Size source, Rect area, Scaling scaling) {
  const float factor = scaling == Scaling::Fit ? std::min(area.width / source.width, area.height / source.height) : 1;
  const Size size{source.width * factor, source.height * factor};
  return {area.x + (area.width - size.width) / 2, area.y + (area.height - size.height) / 2, size.width, size.height};
}

namespace {

Task<PrintResult<void>> AppendRasterPage(Bitmap bitmap, Bytes& bytes, std::vector<std::size_t>& page_ends) {
  auto png = co_await bitmap.EncodeAsync();
  if (png.empty()) {
    co_return Failure<void>(PrintErrorCode::RenderFailed, "The encoded print page is empty");
  }
  if (png.size() > maximum_source_bytes - bytes.size()) {
    co_return Failure<void>(PrintErrorCode::RenderFailed, "Encoded print pages are limited to 256 MiB per request");
  }
  if (bytes.empty()) {
    bytes = std::move(png);
  } else {
    bytes.insert(bytes.end(), png.begin(), png.end());
  }
  page_ends.push_back(bytes.size());
  co_return PrintResult<void>::Success();
}

} // namespace

PrintResult<std::vector<PagePainter>> SelectPainters(const PrintableDocument& document, PageGeometry geometry,
                                                    const std::vector<PageRange>& ranges) {
  using Result = PrintResult<std::vector<PagePainter>>;
  auto pages = document.paginate(geometry);
  if (!pages.Succeeded()) return Result::Failure(std::move(pages).Error());
  const auto selected = SelectPages(pages.Value().size(), ranges);
  if (!selected.Succeeded()) return Result::Failure(selected.Error());
  std::vector<PagePainter> painters;
  painters.reserve(selected.Value().size());
  for (const auto number : selected.Value()) {
    auto& painter = pages.Value()[number - 1];
    if (!painter) return Failure<std::vector<PagePainter>>(PrintErrorCode::InvalidDocument, "A selected page has no painter");
    painters.push_back(std::move(painter));
  }
  return Result::Success(std::move(painters));
}

Drawing RecordPage(const PagePainter& painter, PageGeometry geometry) {
  Drawing drawing;
  PaintContext paint(drawing, {0, 0, geometry.paper_size.width, geometry.paper_size.height});
  paint.PushClip(geometry.printable_area);
  painter(paint);
  paint.PopClip();
  paint.Finish();
  return drawing;
}

PrintResult<Bitmap> ReplayPage(const Drawing& drawing, Size paper_size) {
  // Increase output density without letting a large sheet exhaust the renderer's pixel budget.
  const double width = paper_size.width;
  const double height = paper_size.height;
  const auto scale = static_cast<float>(std::min({3.0, std::sqrt(8'000'000.0 / (width * height)),
      8192.0 / width, 8192.0 / height}));
  auto rendered = drawing.RenderBitmap(paper_size, scale);
  if (!rendered.Succeeded()) {
    const auto code = rendered.Error() == SnapshotError::UnsupportedContent
        ? PrintErrorCode::Unsupported : PrintErrorCode::RenderFailed;
    return Failure<Bitmap>(code, "The renderer could not reproduce the complete print page");
  }
  return PrintResult<Bitmap>::Success(std::move(rendered).Value());
}

Task<PrintResult<void>> PrepareRasterPages(Document& document, PageGeometry geometry) {
  const auto* printable = std::get_if<PrintableDocument>(&document.source);
  const auto* bitmap_source = std::get_if<BitmapSource>(&document.source);
  if (!printable && !bitmap_source) {
    co_return PrintResult<void>::Success();
  }

  try {
    auto bytes = std::make_shared<Bytes>();
    RasterPages output{bytes, {}, {0, 0, geometry.paper_size.width, geometry.paper_size.height}};
    if (bitmap_source) {
      auto selected = SelectPages(1, document.options.pages);
      if (!selected.Succeeded()) {
        co_return PrintResult<void>::Failure(std::move(selected).Error());
      }
      const auto size = bitmap_source->physical_size.value_or(bitmap_source->bitmap.IntrinsicSize());
      output.target = PlacePage(size, geometry.printable_area, document.options.scaling);
      auto appended = co_await AppendRasterPage(bitmap_source->bitmap, *bytes, output.page_ends);
      if (!appended.Succeeded()) {
        co_return appended;
      }
    } else {
      auto pages = SelectPainters(*printable, geometry, document.options.pages);
      if (!pages.Succeeded()) {
        co_return PrintResult<void>::Failure(std::move(pages).Error());
      }
      for (const auto& painter : pages.Value()) {
        co_await Delay(std::chrono::milliseconds::zero());
        auto bitmap = ReplayPage(RecordPage(painter, geometry), geometry.paper_size);
        if (!bitmap.Succeeded()) {
          co_return PrintResult<void>::Failure(std::move(bitmap).Error());
        }
        auto appended = co_await AppendRasterPage(std::move(bitmap).Value(), *bytes, output.page_ends);
        if (!appended.Succeeded()) {
          co_return appended;
        }
      }
    }
    document.source = std::move(output);
    document.options.pages.clear();
    co_return PrintResult<void>::Success();
  } catch (const std::exception& error) {
    co_return Failure<void>(PrintErrorCode::RenderFailed, error.what());
  } catch (...) {
    co_return Failure<void>(PrintErrorCode::RenderFailed, "The print page callback failed");
  }
}

#if !defined(__APPLE__) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(_WIN32) && !defined(HUXERUI_PRINT_PLATFORM_BACKEND)
std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<Backend>();
}
#endif

} // namespace detail

struct PrintService::Impl {
  std::shared_ptr<detail::Backend> backend = detail::CreateBackend();
  std::shared_ptr<std::atomic_bool> dialog_active = std::make_shared<std::atomic_bool>(false);

  static Task<PrintResult<PrintCapabilities>> CapabilitiesAsync(std::shared_ptr<Impl> self) {
    co_return PrintResult<PrintCapabilities>::Success(self->backend->Capabilities());
  }

  static Task<PrintResult<std::vector<Printer>>> EnumerateAsync(std::shared_ptr<Impl> self) {
    co_return co_await self->backend->EnumerateAsync();
  }

  static Task<PrintResult<std::optional<Printer>>> PickAsync(std::shared_ptr<Impl> self, WindowHandle owner) {
    if (!owner.IsOpen()) {
      co_return Failure<std::optional<Printer>>(PrintErrorCode::Unavailable, "The originating print window has closed");
    }
    co_return co_await self->backend->PickAsync(std::move(owner));
  }

  static Task<PrintResult<PrinterCapabilities>> QueryAsync(std::shared_ptr<Impl> self, Printer printer) {
    auto id = self->backend->PrinterId(printer);
    if (!id) {
      co_return Failure<PrinterCapabilities>(PrintErrorCode::Unavailable, "The printer does not belong to this service");
    }
    co_return co_await self->backend->QueryAsync(std::move(*id));
  }

  template <class Input>
  static Task<PrintResult<Submission>> PrintAsync(std::shared_ptr<Impl> self, std::optional<WindowHandle> owner,
      std::optional<Printer> printer, Input input, PrintOptions options) {
    auto valid = ValidateOptions(options);
    if (!valid.Succeeded()) {
      co_return PrintResult<Submission>::Failure(std::move(valid).Error());
    }

    const auto capabilities = self->backend->Capabilities();
    std::optional<std::string> printer_id;
    std::shared_ptr<void> lease;
    if (owner) {
      if (!owner->IsOpen()) {
        co_return Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed");
      }
      if (!capabilities.can_show_dialog) {
        co_return Failure<Submission>(PrintErrorCode::Unsupported, "System printing is unavailable");
      }
      if (self->dialog_active->exchange(true)) {
        co_return Failure<Submission>(PrintErrorCode::Busy, "A print dialog is already active");
      }
      lease = std::shared_ptr<void>(nullptr, [active = self->dialog_active](void*) { active->store(false); });
    } else {
      printer_id = self->backend->PrinterId(*printer);
      if (!printer_id) {
        co_return Failure<Submission>(PrintErrorCode::Unavailable, "The printer does not belong to this service");
      }
      if (!capabilities.can_submit_directly) {
        co_return Failure<Submission>(PrintErrorCode::Unsupported, "Direct printing is unavailable");
      }
    }

    auto prepared = co_await MakeDocument(std::move(input), std::move(options));
    if (!prepared.Succeeded()) {
      co_return PrintResult<Submission>::Failure(std::move(prepared).Error());
    }
    auto document = std::move(prepared).Value();
    document.dialog_lease = std::move(lease);
    if (document.options.title.empty()) {
      document.options.title = "Print document";
    }
    if (owner) {
      if (!owner->IsOpen()) {
        co_return Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed");
      }
      co_return co_await self->backend->ShowAsync(std::move(*owner), std::move(document));
    }
    co_return co_await self->backend->SubmitAsync(std::move(*printer_id), std::move(document));
  }
};

PrintService::PrintService(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

Task<PrintResult<PrintCapabilities>> PrintService::QueryCapabilitiesAsync() const {
  return Impl::CapabilitiesAsync(impl_);
}

Task<PrintResult<Submission>> PrintService::ShowDialogAsync(WindowHandle owner, File file,
    PrintOptions options) const {
  return Impl::PrintAsync(impl_, std::move(owner), {}, std::move(file), std::move(options));
}

Task<PrintResult<Submission>> PrintService::ShowDialogAsync(WindowHandle owner, FileReference file,
    PrintOptions options) const {
  return Impl::PrintAsync(impl_, std::move(owner), {}, std::move(file), std::move(options));
}

Task<PrintResult<Submission>> PrintService::ShowDialogAsync(WindowHandle owner, PrintableDocument document,
    PrintOptions options) const {
  return Impl::PrintAsync(impl_, std::move(owner), {}, std::move(document), std::move(options));
}

Task<PrintResult<std::vector<Printer>>> PrintService::EnumeratePrintersAsync() const {
  return Impl::EnumerateAsync(impl_);
}

Task<PrintResult<std::optional<Printer>>> PrintService::PickPrinterAsync(WindowHandle owner) const {
  return Impl::PickAsync(impl_, std::move(owner));
}

Task<PrintResult<PrinterCapabilities>> PrintService::QueryPrinterCapabilitiesAsync(Printer printer) const {
  return Impl::QueryAsync(impl_, std::move(printer));
}

Task<PrintResult<Submission>> PrintService::SubmitAsync(Printer printer, File file,
    PrintOptions options) const {
  return Impl::PrintAsync(impl_, {}, std::move(printer), std::move(file), std::move(options));
}

Task<PrintResult<Submission>> PrintService::SubmitAsync(Printer printer, FileReference file,
    PrintOptions options) const {
  return Impl::PrintAsync(impl_, {}, std::move(printer), std::move(file), std::move(options));
}

Task<PrintResult<Submission>> PrintService::SubmitAsync(Printer printer, PrintableDocument document,
    PrintOptions options) const {
  return Impl::PrintAsync(impl_, {}, std::move(printer), std::move(document), std::move(options));
}

Task<PrintResult<Submission>> PrintService::SubmitAsync(Printer printer, Bitmap bitmap, PrintOptions options,
    std::optional<Size> physical_size) const {
  return Impl::PrintAsync(impl_, {}, std::move(printer), BitmapSource{std::move(bitmap), physical_size}, std::move(options));
}

void Install(ApplicationContext& context) {
  auto impl = std::make_shared<PrintService::Impl>();
  impl->backend->Register(context);
  context.Provide(std::shared_ptr<PrintService>(new PrintService(std::move(impl))));
}

} // namespace huxerui::print
