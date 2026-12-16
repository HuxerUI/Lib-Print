#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && !TARGET_OS_IPHONE)

#include "print_queue.h"

#include <cups/cups.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace huxerui::print::detail {
namespace {

struct FreeDest {
  void operator()(cups_dest_t* dest) const { cupsFreeDests(1, dest); }
};

using Dest = std::unique_ptr<cups_dest_t, FreeDest>;
using DestInfo = std::unique_ptr<cups_dinfo_t, decltype(&cupsFreeDestInfo)>;

struct Destination {
  Dest dest;
  DestInfo info{nullptr, cupsFreeDestInfo};
};

Destination OpenDestination(const std::string& id) {
  auto name = id.substr(0, id.find('/'));
  const auto instance = name.size() == id.size() ? std::string{} : id.substr(name.size() + 1);
  Dest dest(cupsGetNamedDest(CUPS_HTTP_DEFAULT, name.c_str(), instance.empty() ? nullptr : instance.c_str()));
  DestInfo info(dest ? cupsCopyDestInfo(CUPS_HTTP_DEFAULT, dest.get()) : nullptr, cupsFreeDestInfo);
  return {std::move(dest), std::move(info)};
}

struct Options {
  ~Options() { cupsFreeOptions(count, values); }
  Options() = default;
  Options(const Options&) = delete;
  Options& operator=(const Options&) = delete;

  int count = 0;
  cups_option_t* values = nullptr;
};

bool Supports(const Destination& destination, const char* name, const char* value = nullptr) {
  return cupsCheckDestSupported(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), name, value) != 0;
}

const char* DefaultValue(const Destination& destination, const char* name) {
  if (const auto value = cupsGetOption(name, destination.dest->num_options, destination.dest->options)) {
    return value;
  }
  const auto attribute = cupsFindDestDefault(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), name);
  return attribute ? ippGetString(attribute, 0, nullptr) : nullptr;
}

std::optional<int> DefaultInteger(const Destination& destination, const char* name) {
  const auto attribute = cupsFindDestDefault(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), name);
  return attribute ? std::optional<int>(ippGetInteger(attribute, 0)) : std::nullopt;
}

std::string Diagnostic(std::string message) {
  if (const auto* reason = cupsLastErrorString(); reason && *reason) {
    message += ". ";
    message += reason;
  }
  return message;
}

float Points(int hundredths_mm) {
  return static_cast<float>(hundredths_mm) * 72.0F / 2540.0F;
}

const char* Sides(Duplex duplex) {
  switch (duplex) {
    case Duplex::Simplex: return "one-sided";
    case Duplex::LongEdge: return "two-sided-long-edge";
    case Duplex::ShortEdge: return "two-sided-short-edge";
  }
  return "";
}

const char* ColorOption(ColorMode mode) {
  return mode == ColorMode::Color ? "color" : "monochrome";
}

JobStatus ConvertState(ipp_jstate_t value) {
  switch (value) {
    case IPP_JSTATE_PENDING: return JobStatus::Queued;
    case IPP_JSTATE_HELD:
    case IPP_JSTATE_STOPPED: return JobStatus::Blocked;
    case IPP_JSTATE_PROCESSING: return JobStatus::Printing;
    case IPP_JSTATE_CANCELED: return JobStatus::Cancelled;
    case IPP_JSTATE_ABORTED: return JobStatus::Failed;
    case IPP_JSTATE_COMPLETED: return JobStatus::Completed;
    default: return JobStatus::Unknown;
  }
}

PrintResult<JobStatus> QueryJob(std::string name, int id) {
  cups_job_t* jobs = nullptr;
  const auto count = cupsGetJobs2(CUPS_HTTP_DEFAULT, &jobs, name.c_str(), 1, CUPS_WHICHJOBS_ALL);
  if (count < 0) {
    return Failure<JobStatus>(PrintErrorCode::PlatformFailure, Diagnostic("Could not query the print job"));
  }
  JobStatus result = JobStatus::Unknown;
  for (int index = 0; index < count; ++index) {
    if (jobs[index].id == id) {
      result = ConvertState(jobs[index].state);
      break;
    }
  }
  cupsFreeJobs(count, jobs);
  return PrintResult<JobStatus>::Success(result);
}

PrintResult<void> CancelJob(std::string name, int id) {
  if (cupsCancelJob2(CUPS_HTTP_DEFAULT, name.c_str(), id, 0) >= IPP_STATUS_ERROR_BAD_REQUEST) {
    return Failure<void>(PrintErrorCode::PlatformFailure, Diagnostic("Could not cancel the print job"));
  }
  return PrintResult<void>::Success();
}

} // namespace

PrintResult<std::vector<QueueInfo>> EnumerateQueues() {
  cups_dest_t* destinations = nullptr;
  const auto count = cupsGetDests2(CUPS_HTTP_DEFAULT, &destinations);
  if (count < 0 || (count == 0 && cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST)) {
    return Failure<std::vector<QueueInfo>>(PrintErrorCode::PlatformFailure,
                                         Diagnostic("Could not list the system print queues"));
  }
  std::vector<QueueInfo> result;
  for (int index = 0; index < count; ++index) {
    const auto& dest = destinations[index];
    const auto label = cupsGetOption("printer-info", dest.num_options, dest.options);
    std::string id = dest.name;
    std::string name = label && *label ? label : dest.name;
    if (dest.instance) {
      id += '/';
      id += dest.instance;
      name += " / ";
      name += dest.instance;
    }
    result.push_back({std::move(id), std::move(name)});
  }
  cupsFreeDests(count, destinations);
  return PrintResult<std::vector<QueueInfo>>::Success(std::move(result));
}

PrintResult<PrinterCapabilities> QueryQueue(const std::string& id) {
  const auto destination = OpenDestination(id);
  if (!destination.info) {
    return Failure<PrinterCapabilities>(PrintErrorCode::Unavailable, Diagnostic("The printer is unavailable"));
  }
  PrinterCapabilities result;
  const int count = cupsGetDestMediaCount(CUPS_HTTP_DEFAULT, destination.dest.get(),
                                         destination.info.get(), CUPS_MEDIA_FLAGS_DEFAULT);
  for (int index = 0; index < count; ++index) {
    cups_size_t media{};
    if (cupsGetDestMediaByIndex(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), index,
                              CUPS_MEDIA_FLAGS_DEFAULT, &media)) {
      if (!result.papers) result.papers.emplace();
      const auto name = cupsLocalizeDestMedia(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(),
                                            CUPS_MEDIA_FLAGS_DEFAULT, &media);
      result.papers->push_back({name ? name : media.media,
          {Points(std::min(media.width, media.length)), Points(std::max(media.width, media.length))}});
    }
  }
  for (const auto orientation : {Orientation::Portrait, Orientation::Landscape}) {
    if (Supports(destination, "orientation-requested", orientation == Orientation::Portrait ? "3" : "4")) {
      if (!result.orientations) result.orientations.emplace();
      result.orientations->push_back(orientation);
    }
  }
  for (const auto side : {Duplex::Simplex, Duplex::LongEdge, Duplex::ShortEdge}) {
    if (Supports(destination, "sides", Sides(side))) {
      if (!result.duplex_modes) result.duplex_modes.emplace();
      result.duplex_modes->push_back(side);
    }
  }
  for (const auto mode : {ColorMode::Color, ColorMode::Grayscale}) {
    if (Supports(destination, "print-color-mode", ColorOption(mode))) {
      if (!result.color_modes) result.color_modes.emplace();
      result.color_modes->push_back(mode);
    }
  }
  if (auto copies = cupsFindDestSupported(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), "copies")) {
    int upper = 0;
    if (ippGetValueTag(copies) == IPP_TAG_RANGE) {
      ippGetRange(copies, 0, &upper);
    } else if (ippGetValueTag(copies) == IPP_TAG_INTEGER) {
      upper = ippGetInteger(copies, 0);
    }
    if (upper > 0) result.max_copies = static_cast<std::size_t>(upper);
  }
  return PrintResult<PrinterCapabilities>::Success(std::move(result));
}

PrintResult<QueueSetup> ConfigureQueue(const std::string& id, const PrintSettings& settings) {
  const auto destination = OpenDestination(id);
  if (!destination.info) {
    return Failure<QueueSetup>(PrintErrorCode::Unavailable, Diagnostic("The printer is unavailable"));
  }
  QueueSetup result;
  const auto set = [&](const char* name, const std::string& value) {
    if (!Supports(destination, name, value.c_str())) {
      return false;
    }
    result.options.emplace_back(name, value);
    return true;
  };
  if ((settings.copies && !set("copies", std::to_string(*settings.copies))) ||
      (settings.duplex && !set("sides", Sides(*settings.duplex))) ||
      (settings.color && !set("print-color-mode", ColorOption(*settings.color)))) {
    return Failure<QueueSetup>(PrintErrorCode::Unsupported, "The printer cannot honor the requested copies, sides or color");
  }

  const auto orientation = settings.orientation.value_or(
      DefaultInteger(destination, "orientation-requested") == 4 ? Orientation::Landscape : Orientation::Portrait);
  if (settings.orientation && !set("orientation-requested", orientation == Orientation::Landscape ? "4" : "3")) {
    return Failure<QueueSetup>(PrintErrorCode::Unsupported, "The printer cannot honor the requested orientation");
  }
  if (Supports(destination, "print-scaling", "none")) {
    result.options.emplace_back("print-scaling", "none");
  }

  cups_size_t media{};
  const auto flags = CUPS_MEDIA_FLAGS_EXACT |
      (settings.duplex && *settings.duplex != Duplex::Simplex ? CUPS_MEDIA_FLAGS_DUPLEX : CUPS_MEDIA_FLAGS_DEFAULT);
  if (settings.paper_size) {
    const auto size = *settings.paper_size;
    constexpr float units_per_point = 2540.0F / 72.0F;
    if (size.width > 100000 || size.height > 100000 ||
        !cupsGetDestMediaBySize(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(),
                              static_cast<int>(std::lround(size.width * units_per_point)),
                              static_cast<int>(std::lround(size.height * units_per_point)), flags, &media)) {
      return Failure<QueueSetup>(PrintErrorCode::Unsupported, "The printer does not report a matching paper size");
    }
  } else {
    const auto preferred = DefaultValue(destination, "media");
    if ((!preferred || !cupsGetDestMediaByName(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(),
                                              preferred, flags, &media)) &&
        !cupsGetDestMediaDefault(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), flags, &media)) {
      return Failure<QueueSetup>(PrintErrorCode::Unavailable, "The printer did not report its default paper geometry");
    }
  }
  result.options.emplace_back("media", media.media);

  const bool landscape = orientation == Orientation::Landscape;
  Size size{Points(landscape ? media.length : media.width), Points(landscape ? media.width : media.length)};
  const Rect imageable{
      Points(landscape ? media.bottom : media.left), Points(landscape ? media.left : media.top),
      Points(landscape ? media.length - media.top - media.bottom : media.width - media.left - media.right),
      Points(landscape ? media.width - media.left - media.right : media.length - media.top - media.bottom),
  };
  const auto geometry = ResolveGeometry(size, imageable, orientation, settings.margins);
  if (!geometry.Succeeded()) {
    return PrintResult<QueueSetup>::Failure(geometry.Error());
  }
  result.geometry = geometry.Value();
  return PrintResult<QueueSetup>::Success(std::move(result));
}

PrintResult<Submission> SendToQueue(std::stop_token stop, std::string id, std::string title,
                                    QueueSetup setup, Bytes pdf) {
  if (stop.stop_requested()) {
    return Failure<Submission>(PrintErrorCode::Cancelled, "Print submission stopped");
  }
  const auto destination = OpenDestination(id);
  if (!destination.info) {
    return Failure<Submission>(PrintErrorCode::Unavailable, Diagnostic("The printer is unavailable"));
  }
  Options options;
  for (const auto& [name, value] : setup.options) {
    options.count = cupsAddOption(name.c_str(), value.c_str(), options.count, &options.values);
  }

  int job = 0;
  if (cupsCreateDestJob(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), &job, title.c_str(),
                       options.count, options.values) >= IPP_STATUS_ERROR_BAD_REQUEST || job <= 0) {
    return Failure<Submission>(PrintErrorCode::PlatformFailure, Diagnostic("The queue rejected the print job"));
  }
  const std::string queue = destination.dest->name;
  if (stop.stop_requested() ||
      cupsStartDestDocument(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get(), job,
                            title.c_str(), "application/pdf", 0, nullptr, 1) != HTTP_STATUS_CONTINUE) {
    const auto message = Diagnostic("The queue could not start the print document");
    (void)cupsCancelJob2(CUPS_HTTP_DEFAULT, queue.c_str(), job, 0);
    return Failure<Submission>(stop.stop_requested() ? PrintErrorCode::Cancelled : PrintErrorCode::PlatformFailure,
                               message);
  }
  const auto written = cupsWriteRequestData(CUPS_HTTP_DEFAULT, reinterpret_cast<const char*>(pdf.data()), pdf.size());
  const auto finish = cupsFinishDestDocument(CUPS_HTTP_DEFAULT, destination.dest.get(), destination.info.get());
  if (written != HTTP_STATUS_CONTINUE || finish >= IPP_STATUS_ERROR_BAD_REQUEST) {
    const auto message = Diagnostic("The queue did not accept the print document");
    (void)cupsCancelJob2(CUPS_HTTP_DEFAULT, queue.c_str(), job, 0);
    return Failure<Submission>(PrintErrorCode::PlatformFailure, message);
  }
  return PrintResult<Submission>::Success({SubmissionOutcome::Accepted,
      Access::MakeJob([queue, job] { return RunWorker(QueryJob, queue, job); },
                      [queue, job] { return RunWorker(CancelJob, queue, job); })});
}

} // namespace huxerui::print::detail

#endif
