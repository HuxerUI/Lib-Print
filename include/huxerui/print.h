#pragma once

/// @file
/// @brief System printing for files, application-drawn pages, and bitmaps.
///
/// Include <huxerui/print.h> and link HuxerUI::Print, or use `import Print;` with mcpp.
/// Register Install() in AppOptions::application_hooks, then acquire PrintService with UseService().

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <huxerui/app.h>
#include <huxerui/bitmap.h>
#include <huxerui/file.h>
#include <huxerui/geometry.h>
#include <huxerui/paint.h>

namespace huxerui::print {

namespace detail {
struct Access;
}

/// @brief Portable failure categories for print preparation and system operations.
enum class PrintErrorCode {
  Unsupported,       ///< No backend provides the requested operation or setting.
  Unavailable,       ///< A required window, destination, or service is no longer available.
  Busy,              ///< The platform print presentation is already in use.
  InvalidSettings,   ///< At least one option is invalid or the resulting printable area is empty.
  InvalidPageRange,  ///< A page range is malformed or names a page outside the source document.
  ReadFailed,        ///< The source could not be read. The underlying I/O error may provide more detail.
  UnsupportedFormat, ///< The file's encoding is unavailable on this platform.
  InvalidDocument,   ///< The source is damaged, locked, empty, or otherwise cannot be printed.
  RenderFailed,      ///< Drawing or encoding the selected pages failed.
  PlatformFailure,  ///< A system operation failed without a more specific portable category.
  Cancelled          ///< Print preparation stopped after receiving a stop request.
};

/// @brief An operation failure with optional source I/O details.
struct PrintError {
  /// Category for programmatic decisions.
  PrintErrorCode code = PrintErrorCode::PlatformFailure;
  /// Human-readable diagnostic. Its wording may vary by platform.
  std::string message;
  /// The original source I/O failure, when available.
  std::optional<IoError> io_error{};
};

/// @brief A HuxerUI result carrying an owned value or a PrintError.
/// @tparam T Success payload. Use void for an operation that returns no value.
template <class T> using PrintResult = Result<T, PrintError>;

/// @brief Inclusive source page range using one-based numbering.
struct PageRange {
  /// First selected page.
  std::size_t first = 1;
  /// Last selected page, greater than or equal to first.
  std::size_t last = 1;
};

/// @brief Orientation of the requested paper.
enum class Orientation {
  Portrait,  ///< The short edge is horizontal.
  Landscape  ///< The long edge is horizontal.
};

/// @brief Placement of a fixed-size PDF or image page.
enum class Scaling {
  Fit,        ///< Center and scale proportionally to fit inside the printable area.
  ActualSize  ///< Center at physical size and clip to the printable area.
};

/// @brief Requested two-sided printing and binding edge.
enum class Duplex {
  Simplex,   ///< Print on one side of the sheet.
  LongEdge,  ///< Print on both sides with long-edge binding.
  ShortEdge  ///< Print on both sides with short-edge binding.
};

/// @brief Color mode requested from the system destination.
enum class ColorMode {
  Color,      ///< Print in color when the destination supports it.
  Grayscale  ///< Use the destination's monochrome mode.
};

/// @brief Nonnegative document insets from the oriented paper edges, in points.
struct Margins {
  /// Distance down from the top edge.
  float top = 0;
  /// Distance in from the right edge.
  float right = 0;
  /// Distance up from the bottom edge.
  float bottom = 0;
  /// Distance in from the left edge.
  float left = 0;
};

/// @brief Optional print settings. One point is 1/72 inch.
///
/// Unset destination settings use system defaults. The dialog may replace the destination suggestions.
/// SubmitAsync() applies or rejects every explicit destination setting. Document margins intersect the
/// device's printable area and apply to both dialog and direct printing.
struct PrintSettings {
  /// Requested paper in its portrait orientation, expressed as short edge by long edge.
  std::optional<Size> paper_size;
  /// Orientation to apply to the requested or default paper.
  std::optional<Orientation> orientation;
  /// Document insets inside the edges of the oriented sheet.
  std::optional<Margins> margins;
  /// Positive number of copies.
  std::optional<std::size_t> copies;
  /// Side count and binding edge.
  std::optional<Duplex> duplex;
  /// Output color mode.
  std::optional<ColorMode> color;
};

/// @brief Options for a print request.
struct PrintOptions {
  /// Empty selects every page. Overlapping ranges are merged and pages are printed in source order.
  /// Ranges are checked after the source page count is known, including after application pagination.
  std::vector<PageRange> pages{};
  /// Placement of fixed-size file and bitmap pages. Leave this at Fit for a PrintableDocument,
  /// whose painters draw directly in the resolved paper coordinates.
  Scaling scaling = Scaling::Fit;
  /// Destination preferences and application margins.
  PrintSettings settings{};
  /// UTF-8 job title. An empty title uses the file name or a platform default.
  std::string title{};
};

/// @brief Paper and content bounds for one pagination pass, in points (1/72 inch).
struct PageGeometry {
  /// Width and height of the sheet after applying orientation.
  Size paper_size;
  /// Content rectangle measured from the sheet's top-left corner, after applying document margins
  /// and any printable bounds reported by the destination.
  Rect printable_area;
  /// Orientation applied to the sheet.
  Orientation orientation = Orientation::Portrait;
};

/// @brief Draws one page on the application thread in the paper's top-left coordinate space.
///
/// Draw in points with positive Y down. Lib-Print clips drawing to PageGeometry::printable_area
/// and finishes the recording. Balance any clips and transforms pushed by the callback and use
/// the PaintContext only during the call. Only selected pages are painted.
using PagePainter = std::function<void(PaintContext&)>;

/// @brief An application-owned source that paginates and draws against the resolved paper geometry.
///
/// The interactive flow can paginate the same document again when the paper geometry changes.
/// Backends that encode application-drawn pages limit the encoded page data to 256 MiB per layout.
struct PrintableDocument {
  /// Returns one painter for each page, in document order, or a diagnostic failure.
  /// Called on the application thread. Return a consistent result for the same owned data and page geometry.
  /// Keep the data captured by the paginator and its painters alive for the entire print request.
  std::function<PrintResult<std::vector<PagePainter>>(PageGeometry)> paginate;
};

/// @brief Operations the current backend can offer, independent of a particular printer.
struct PrintCapabilities {
  /// A system dialog or browser print flow is available.
  bool can_show_dialog = false;
  /// The application can obtain a printer list.
  bool can_enumerate_printers = false;
  /// The application can ask the system to select a printer without submitting a job.
  bool can_pick_printer = false;
  /// The backend accepts direct submissions addressed to a Printer.
  bool can_submit_directly = false;
};

/// @brief A paper size reported by a particular destination.
struct Paper {
  /// Display name reported by the destination.
  std::string name;
  /// Physical dimensions in points with the short edge first.
  Size size;
};

/// @brief A best-effort snapshot of the selectable settings for a printer.
///
/// An absent field means the system did not report the information.
struct PrinterCapabilities {
  /// Reported paper sizes.
  std::optional<std::vector<Paper>> papers;
  /// Supported paper orientations.
  std::optional<std::vector<Orientation>> orientations;
  /// Supported side counts and binding edges.
  std::optional<std::vector<Duplex>> duplex_modes;
  /// Supported color modes.
  std::optional<std::vector<ColorMode>> color_modes;
  /// Highest copy count reported by the destination.
  std::optional<std::size_t> max_copies;
};

/// @brief An application-scoped handle to a system print destination.
class Printer {
public:
  /// @brief Reads the display name captured when the handle was acquired.
  /// @return A UTF-8 name, or an empty string if the moved-from handle has no destination.
  std::string Name() const;

private:
  struct Impl;
  explicit Printer(std::shared_ptr<const Impl> impl);
  std::shared_ptr<const Impl> impl_;
  friend struct detail::Access;
};

/// @brief Latest status reported by the system for a tracked job.
enum class JobStatus {
  Pending,    ///< The job exists and has yet to enter the queue.
  Queued,     ///< The system has accepted the job into its queue.
  Printing,   ///< The system reports active processing.
  Blocked,    ///< The system reports that the job is waiting for intervention.
  Completed,  ///< The system reported completion of its workflow.
  Cancelled,  ///< The system confirmed cancellation.
  Failed,     ///< The system reported failure after the job was created.
  Unknown     ///< The system has no usable status for the job.
};

/// @brief An application-owned reference to a job that the backend can track.
class PrintJob {
public:
  /// @brief Checks whether this handle can ask the system for job status.
  /// @return True when the backend provides a status operation for this handle.
  bool CanQueryStatus() const noexcept;

  /// @brief Queries the latest system status of this job.
  /// @return A lazy task yielding the observed status or a diagnostic failure.
  Task<PrintResult<JobStatus>> QueryStatusAsync() const;

  /// @brief Checks whether this handle can send a cancellation request.
  /// @return True when the backend provides cancellation. The job may already be terminal.
  bool CanCancel() const noexcept;

  /// @brief Requests system cancellation of this job.
  /// @return A lazy task yielding success when the cancellation request is issued, or a diagnostic failure.
  /// Use QueryStatusAsync() to observe the current job status.
  Task<PrintResult<void>> CancelAsync() const;

private:
  struct Impl;
  explicit PrintJob(std::shared_ptr<const Impl> impl);
  std::shared_ptr<const Impl> impl_;
  friend struct detail::Access;
};

/// @brief Outcome observable when the submission task finishes.
enum class SubmissionOutcome {
  Accepted,    ///< The system accepted the job or its file destination.
  Cancelled,   ///< The system reported that the user dismissed the operation before submission.
  FlowOpened,  ///< The browser entered its printing flow. The submission result is unknown.
  Unknown     ///< The platform provided no definitive submission signal.
};

/// @brief Observable result of a system print flow or direct submission.
struct Submission {
  /// Strongest outcome reported by the platform.
  SubmissionOutcome outcome = SubmissionOutcome::Unknown;
  /// Present when this application obtained a trackable job.
  std::optional<PrintJob> job;
};

/// @brief Application service for printing and system destinations.
///
/// Start and await operations in a HuxerUI TaskScope on the application thread. Use the originating
/// window's task scope to present a system dialog. Input files are read into one immutable snapshot per
/// request, up to 256 MiB. Supported source encodings depend on the backend. Task cancellation suppresses
/// result delivery. Application-drawn documents can be cancelled between pages. Cancel accepted jobs
/// through PrintJob when available.
/// @code{.cpp}
/// Task<PrintResult<Submission>> PrintSelected(WindowHandle owner, FileReference pdf) {
///   auto printing = UseService<PrintService>();
///   co_return co_await printing->ShowDialogAsync(owner, std::move(pdf), {.pages = {{2, 4}}});
/// }
/// @endcode
class PrintService final {
public:
  /// @brief Checks operations provided by the current print backend.
  /// @return A lazy task yielding a capability snapshot or a diagnostic failure.
  Task<PrintResult<PrintCapabilities>> QueryCapabilitiesAsync() const;

  /// @brief Opens the platform print dialog or browser print flow for a local file.
  /// @param owner Originating window for presentation.
  /// @param file Ordinary local PDF, PNG, or JPEG file.
  /// @param options Page ranges, scaling, document margins, and destination preferences.
  /// @return A lazy task yielding the observable outcome or a diagnostic failure.
  Task<PrintResult<Submission>> ShowDialogAsync(WindowHandle owner, File file, PrintOptions options = {}) const;

  /// @brief Opens the platform print dialog or browser print flow for a retained file reference.
  /// @param owner Originating window for presentation.
  /// @param file Ordinary PDF, PNG, or JPEG reference, retained through its last source read.
  /// @param options Page ranges, scaling, document margins, and destination preferences.
  /// @return A lazy task yielding the observable outcome or a diagnostic failure.
  Task<PrintResult<Submission>> ShowDialogAsync(WindowHandle owner, FileReference file,
      PrintOptions options = {}) const;

  /// @brief Opens the platform print dialog or browser print flow for an application-drawn document.
  /// Platforms that report paper or printable-area changes during setup can request a new layout.
  /// Web lays out pages at the requested or default geometry before opening the browser's print dialog.
  ///
  /// @param owner Originating window for presentation.
  /// @param document Paginator and owned data for drawing the selected pages.
  /// @param options Page ranges, document margins, and destination preferences. Leave scaling at Fit.
  /// @return A lazy task yielding the observable outcome or a diagnostic failure.
  Task<PrintResult<Submission>> ShowDialogAsync(WindowHandle owner, PrintableDocument document,
      PrintOptions options = {}) const;

  /// @brief Lists destinations visible to the application.
  /// @return A lazy task yielding zero or more printer handles, or a diagnostic failure.
  Task<PrintResult<std::vector<Printer>>> EnumeratePrintersAsync() const;

  /// @brief Presents a system printer picker without submitting a document.
  /// @param owner Originating window for presentation.
  /// @return A lazy task yielding a selected printer, an empty value on dismissal, or a diagnostic failure.
  Task<PrintResult<std::optional<Printer>>> PickPrinterAsync(WindowHandle owner) const;

  /// @brief Queries the settings reported for a printer.
  /// @param printer Destination acquired from this service.
  /// @return A lazy task yielding the reported settings or a diagnostic failure.
  Task<PrintResult<PrinterCapabilities>> QueryPrinterCapabilitiesAsync(Printer printer) const;

  /// @brief Submits a local file to an acquired destination without showing a print dialog.
  /// @param printer Destination acquired from this service.
  /// @param file Ordinary local PDF, PNG, or JPEG file.
  /// @param options Page ranges, scaling, document margins, and required destination settings.
  /// @return A lazy task yielding the observable outcome or a diagnostic failure.
  Task<PrintResult<Submission>> SubmitAsync(Printer printer, File file, PrintOptions options = {}) const;

  /// @brief Submits a retained file reference without showing a print dialog.
  /// @param printer Destination acquired from this service.
  /// @param file Ordinary PDF, PNG, or JPEG reference, retained through its last source read.
  /// @param options Page ranges, scaling, document margins, and required destination settings.
  /// @return A lazy task yielding the observable outcome or a diagnostic failure.
  Task<PrintResult<Submission>> SubmitAsync(Printer printer, FileReference file, PrintOptions options = {}) const;

  /// @brief Paginates and submits an application-drawn document without showing a print dialog.
  /// @param printer Destination acquired from this service.
  /// @param document Paginator and owned data for drawing the selected pages.
  /// @param options Page ranges, document margins, and required destination settings. Leave scaling at Fit.
  /// @return A lazy task yielding the observable outcome or a diagnostic failure.
  Task<PrintResult<Submission>> SubmitAsync(Printer printer, PrintableDocument document, PrintOptions options = {}) const;

  /// @brief Submits an in-memory bitmap as one page without showing a print dialog.
  /// @param printer Destination acquired from this service.
  /// @param bitmap Source pixels, retained by the returned task.
  /// @param options Page selection, placement, document margins, and required destination settings.
  /// @param physical_size Width and height in points. Required for ActualSize. Fit uses the pixel
  /// aspect ratio when no physical size is supplied.
  /// @return A lazy task yielding the observable outcome or a diagnostic failure.
  Task<PrintResult<Submission>> SubmitAsync(Printer printer, Bitmap bitmap, PrintOptions options = {},
      std::optional<Size> physical_size = {}) const;

private:
  struct Impl;
  explicit PrintService(std::shared_ptr<Impl> impl);
  std::shared_ptr<Impl> impl_;
  friend void Install(ApplicationContext& context);
};

/// @brief Registers PrintService for the lifetime of the HuxerUI application.
/// @param context Application being initialized. Register this hook once in AppOptions::application_hooks.
void Install(ApplicationContext& context);

} // namespace huxerui::print
