#pragma once

#include <huxerui/print.h>

#include <functional>
#include <stop_token>
#include <string_view>

namespace huxerui::print::detail {

enum class FileFormat { Pdf, Png, Jpeg };

struct PageGeometry {
  Size paper_size;
  Rect printable_area;
  Orientation orientation;
};

struct Document {
  PrintOptions options;
  std::shared_ptr<const Bytes> bytes;
  FileFormat format = FileFormat::Pdf;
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
Size ImageDpi(const Document& document);
PrintResult<PageGeometry> ResolveGeometry(Size paper_size, Rect imageable_area, Orientation orientation,
                                          const std::optional<Margins>& margins);
PrintResult<std::vector<std::size_t>> SelectPages(std::size_t page_count, std::vector<PageRange> ranges);
Rect PlacePage(Size source, Rect area, Scaling scaling);

} // namespace huxerui::print::detail
