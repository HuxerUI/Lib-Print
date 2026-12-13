#pragma once

#include <huxerui/print.h>

#include <functional>
#include <span>
#include <stop_token>
#include <string_view>
#include <variant>

namespace huxerui::print::detail {

enum class FileFormat { Pdf, Png, Jpeg };

struct FileSnapshot {
  std::shared_ptr<const Bytes> bytes;
  FileFormat format;
};

struct BitmapSource {
  Bitmap bitmap;
  std::optional<Size> physical_size;
};

struct RasterPages {
  // Pack the PNG pages into one shared buffer for native decoders and the Android transport.
  std::shared_ptr<const Bytes> bytes;
  std::vector<std::size_t> page_ends;
  Rect target;

  std::span<const std::byte> Page(std::size_t index) const {
    const auto begin = index == 0 ? 0 : page_ends[index - 1];
    return std::span<const std::byte>(*bytes).subspan(begin, page_ends[index] - begin);
  }
};

struct Document {
  PrintOptions options;
  std::variant<FileSnapshot, PrintableDocument, BitmapSource, RasterPages> source;
  std::shared_ptr<void> dialog_lease;
};

template <class T>
PrintResult<T> Failure(PrintErrorCode code, std::string message) {
  return PrintResult<T>::Failure({code, std::move(message)});
}

struct Access {
  static Printer MakePrinter(std::shared_ptr<const void> owner, std::string id, std::string name);
  static std::optional<std::string> PrinterId(const Printer& printer, const void* owner);

  static PrintJob MakeJob(std::function<Task<PrintResult<JobStatus>>()> query,
                          std::function<Task<PrintResult<void>>()> cancel);
};

class Backend {
public:
  virtual ~Backend() = default;

  virtual void Register(ApplicationContext& context);
  virtual PrintCapabilities Capabilities() const;
  virtual Task<PrintResult<std::vector<Printer>>> EnumerateAsync();
  virtual Task<PrintResult<std::optional<Printer>>> PickAsync(WindowHandle owner);
  virtual Task<PrintResult<PrinterCapabilities>> QueryAsync(std::string id);
  virtual Task<PrintResult<Submission>> ShowAsync(WindowHandle owner, Document document);
  virtual Task<PrintResult<Submission>> SubmitAsync(std::string id, Document document);

  Printer MakePrinter(std::string id, std::string name) const;
  std::optional<std::string> PrinterId(const Printer& printer) const;

private:
  std::shared_ptr<const void> identity_ = std::make_shared<const int>(0);
};

std::shared_ptr<Backend> CreateBackend();
Size ImageDpi(const FileSnapshot& file);
PrintResult<PageGeometry> ResolveGeometry(Size paper_size, Rect imageable_area, Orientation orientation,
                                          const std::optional<Margins>& margins);
PrintResult<PageGeometry> RequestedGeometry(const PrintSettings& settings);
PrintResult<std::vector<std::size_t>> SelectPages(std::size_t page_count, std::vector<PageRange> ranges);
Rect PlacePage(Size source, Rect area, Scaling scaling);
PrintResult<std::vector<PagePainter>> SelectPainters(const PrintableDocument& document, PageGeometry geometry,
                                                    const std::vector<PageRange>& ranges);
Drawing RecordPage(const PagePainter& painter, PageGeometry geometry);
PrintResult<Bitmap> ReplayPage(const Drawing& drawing, Size paper_size);
Task<PrintResult<void>> PrepareRasterPages(Document& document, PageGeometry geometry);

} // namespace huxerui::print::detail
