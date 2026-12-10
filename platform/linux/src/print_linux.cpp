#include "../../../src/print_internal.h"
#include "../../cups/src/print_queue.h"

#include <huxerui/linux/platform_registry.h>

#include <cairo-pdf.h>
#include <gtk/gtk.h>
#include <poppler.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>

namespace huxerui::print::detail {
namespace {

using Outcome = PrintResult<Submission>;

template <class T> std::shared_ptr<T> OwnObject(T* object) {
  return {object, [](T* value) { if (value) g_object_unref(value); }};
}

std::string Diagnostic(GError* error, const char* fallback) {
  return error ? error->message : fallback;
}

bool WasCancelled(GError* error) {
  return g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) ||
         g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_CANCELLED) ||
         g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

GtkPrintDialog* CreateDialog(const PrintOptions& options) {
  GtkPrintDialog* dialog = gtk_print_dialog_new();
  gtk_print_dialog_set_modal(dialog, true);
  gtk_print_dialog_set_title(dialog, options.title.c_str());
  GtkPrintSettings* settings = gtk_print_settings_new();
  const auto& values = options.settings;
  gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_OUTPUT_FILE_FORMAT, "pdf");
  if (values.copies) {
    gtk_print_settings_set_n_copies(settings, static_cast<int>(*values.copies));
  }
  if (values.color) {
    gtk_print_settings_set_use_color(settings, *values.color == ColorMode::Color);
  }
  if (values.duplex) {
    gtk_print_settings_set_duplex(settings, *values.duplex == Duplex::LongEdge ? GTK_PRINT_DUPLEX_VERTICAL
        : *values.duplex == Duplex::ShortEdge ? GTK_PRINT_DUPLEX_HORIZONTAL : GTK_PRINT_DUPLEX_SIMPLEX);
  }
  if (values.paper_size || values.orientation) {
    GtkPageSetup* setup = gtk_page_setup_new();
    if (values.paper_size) {
      const auto size = *values.paper_size;
      GtkPaperSize* paper = gtk_paper_size_new_custom("huxerui-paper", "Document paper size",
          size.width, size.height, GTK_UNIT_POINTS);
      gtk_page_setup_set_paper_size_and_default_margins(setup, paper);
      gtk_paper_size_free(paper);
    }
    if (values.orientation) {
      const auto orientation = *values.orientation == Orientation::Portrait
          ? GTK_PAGE_ORIENTATION_PORTRAIT : GTK_PAGE_ORIENTATION_LANDSCAPE;
      gtk_page_setup_set_orientation(setup, orientation);
      gtk_print_settings_set_orientation(settings, orientation);
    }
    gtk_print_dialog_set_page_setup(dialog, setup);
    g_object_unref(setup);
  }
  gtk_print_dialog_set_print_settings(dialog, settings);
  g_object_unref(settings);
  return dialog;
}

using Setup = std::shared_ptr<GtkPrintSetup>;
using SetupResult = PrintResult<Setup>;

Task<SetupResult> RunSetup(WindowHandle owner, std::shared_ptr<GtkPrintDialog> dialog) {
  co_return co_await AwaitCallback<SetupResult>(
      [owner = std::move(owner), dialog](CallbackCompletion<SetupResult> completion) -> std::function<void()> {
    GtkWindow* window = linux::GetPlatformWindow(owner);
    if (!window) {
      completion.Complete(Failure<Setup>(PrintErrorCode::Unavailable, "The originating print window has closed"));
      return {};
    }
    const auto cancellation = OwnObject(g_cancellable_new());
    gtk_print_dialog_setup(dialog.get(), window, cancellation.get(),
        [](GObject* source, GAsyncResult* result, gpointer user) {
          std::unique_ptr<CallbackCompletion<SetupResult>> callback(static_cast<CallbackCompletion<SetupResult>*>(user));
          GError* raw = nullptr;
          GtkPrintSetup* setup = gtk_print_dialog_setup_finish(GTK_PRINT_DIALOG(source), result, &raw);
          const std::unique_ptr<GError, decltype(&g_error_free)> error(raw, g_error_free);
          if (setup) {
            callback->Complete(SetupResult::Success(Setup(setup, gtk_print_setup_unref)));
          } else if (WasCancelled(raw)) {
            callback->Complete(SetupResult::Success({}));
          } else {
            callback->Complete(Failure<Setup>(PrintErrorCode::PlatformFailure,
                                              Diagnostic(raw, "The system print dialog failed")));
          }
        }, new CallbackCompletion<SetupResult>(completion));
    return [cancellation] { g_cancellable_cancel(cancellation.get()); };
  });
}

PrintResult<PageGeometry> SetupGeometry(const Setup& setup, const std::optional<Margins>& margins) {
  auto* page = gtk_print_setup_get_page_setup(setup.get());
  constexpr auto unit = GTK_UNIT_POINTS;
  const Size size{static_cast<float>(gtk_page_setup_get_paper_width(page, unit)),
                  static_cast<float>(gtk_page_setup_get_paper_height(page, unit))};
  const Rect area{static_cast<float>(gtk_page_setup_get_left_margin(page, unit)),
                  static_cast<float>(gtk_page_setup_get_top_margin(page, unit)),
                  static_cast<float>(gtk_page_setup_get_page_width(page, unit)),
                  static_cast<float>(gtk_page_setup_get_page_height(page, unit))};
  const auto orientation = gtk_page_setup_get_orientation(page);
  return ResolveGeometry(size, area,
      orientation == GTK_PAGE_ORIENTATION_LANDSCAPE || orientation == GTK_PAGE_ORIENTATION_REVERSE_LANDSCAPE
          ? Orientation::Landscape : Orientation::Portrait, margins);
}

cairo_status_t AppendPdf(void* output, const unsigned char* bytes, unsigned length) noexcept {
  try {
    auto& result = *static_cast<Bytes*>(output);
    const auto* start = reinterpret_cast<const std::byte*>(bytes);
    result.insert(result.end(), start, start + length);
    return CAIRO_STATUS_SUCCESS;
  } catch (...) {
    return CAIRO_STATUS_WRITE_ERROR;
  }
}

void Clip(cairo_t* context, Rect area) {
  cairo_rectangle(context, area.x, area.y, area.width, area.height);
  cairo_clip(context);
}

PrintResult<std::shared_ptr<GdkPixbuf>> DecodeImage(GBytes* input) {
  const auto stream = OwnObject(g_memory_input_stream_new_from_bytes(input));
  GError* raw = nullptr;
  auto image = OwnObject(gdk_pixbuf_new_from_stream(stream.get(), nullptr, &raw));
  const std::unique_ptr<GError, decltype(&g_error_free)> error(raw, g_error_free);
  if (!image) {
    return Failure<std::shared_ptr<GdkPixbuf>>(PrintErrorCode::InvalidDocument,
        Diagnostic(raw, "The source image could not be decoded"));
  }
  return PrintResult<std::shared_ptr<GdkPixbuf>>::Success(std::move(image));
}

PrintResult<void> DrawImage(cairo_t* context, GdkPixbuf* image, Rect clip, Rect target) {
  const auto width = gdk_pixbuf_get_width(image);
  const auto height = gdk_pixbuf_get_height(image);
  const auto pixels = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>(
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height), cairo_surface_destroy);
  if (cairo_surface_status(pixels.get()) != CAIRO_STATUS_SUCCESS) {
    return Failure<void>(PrintErrorCode::RenderFailed, "Could not allocate a print image surface");
  }
  const auto* input = gdk_pixbuf_read_pixels(image);
  const auto row_stride = gdk_pixbuf_get_rowstride(image);
  const auto channels = gdk_pixbuf_get_n_channels(image);
  auto* output = cairo_image_surface_get_data(pixels.get());
  const auto output_stride = cairo_image_surface_get_stride(pixels.get());
  for (int y = 0; y < height; ++y) {
    const auto* input_row = input + y * row_stride;
    auto* result = reinterpret_cast<std::uint32_t*>(output + y * output_stride);
    for (int x = 0; x < width; ++x, input_row += channels) {
      const unsigned alpha = channels == 4 ? input_row[3] : 255;
      const auto premultiply = [alpha](unsigned channel) { return (channel * alpha + 127) / 255; };
      result[x] = (alpha << 24) | (premultiply(input_row[0]) << 16) |
                  (premultiply(input_row[1]) << 8) | premultiply(input_row[2]);
    }
  }
  cairo_surface_mark_dirty(pixels.get());
  cairo_save(context);
  Clip(context, clip);
  cairo_translate(context, target.x, target.y);
  cairo_scale(context, target.width / width, target.height / height);
  cairo_set_source_surface(context, pixels.get(), 0, 0);
  cairo_paint(context);
  cairo_restore(context);
  cairo_show_page(context);
  return PrintResult<void>::Success();
}

PrintResult<void> RenderFile(std::stop_token stop, const Document& document, const PageGeometry& geometry,
                            cairo_t* context) {
  const auto& file = std::get<FileSnapshot>(document.source);
  const auto input = std::unique_ptr<GBytes, decltype(&g_bytes_unref)>(
      g_bytes_new_static(file.bytes->data(), file.bytes->size()), g_bytes_unref);
  if (file.format == FileFormat::Pdf) {
    GError* raw = nullptr;
    const auto pdf = OwnObject(poppler_document_new_from_bytes(input.get(), nullptr, &raw));
    const std::unique_ptr<GError, decltype(&g_error_free)> error(raw, g_error_free);
    if (!pdf || (poppler_document_get_permissions(pdf.get()) & POPPLER_PERMISSIONS_OK_TO_PRINT) == 0) {
      return Failure<void>(PrintErrorCode::InvalidDocument, Diagnostic(raw, "The PDF is unreadable or disallows printing"));
    }
    const auto ranges = SelectPages(poppler_document_get_n_pages(pdf.get()), document.options.pages);
    if (!ranges.Succeeded()) {
      return PrintResult<void>::Failure(ranges.Error());
    }
    for (const auto number : ranges.Value()) {
      if (stop.stop_requested()) {
        return Failure<void>(PrintErrorCode::Cancelled, "PDF preparation stopped");
      }
      const auto page = OwnObject(poppler_document_get_page(pdf.get(), static_cast<int>(number - 1)));
      if (!page) {
        return Failure<void>(PrintErrorCode::InvalidDocument, "A selected PDF page could not be opened");
      }
      double width = 0, height = 0;
      poppler_page_get_size(page.get(), &width, &height);
      if (width <= 0 || height <= 0 || !std::isfinite(width) || !std::isfinite(height)) {
        return Failure<void>(PrintErrorCode::InvalidDocument, "A PDF page reports invalid dimensions");
      }
      const auto target = PlacePage({static_cast<float>(width), static_cast<float>(height)},
                                    geometry.printable_area, document.options.scaling);
      cairo_save(context);
      Clip(context, geometry.printable_area);
      cairo_translate(context, target.x, target.y);
      cairo_scale(context, target.width / width, target.height / height);
      poppler_page_render_for_printing(page.get(), context);
      cairo_restore(context);
      cairo_show_page(context);
    }
  } else {
    const auto range = SelectPages(1, document.options.pages);
    if (!range.Succeeded()) {
      return PrintResult<void>::Failure(range.Error());
    }
    const auto decoded = DecodeImage(input.get());
    if (!decoded.Succeeded()) {
      return PrintResult<void>::Failure(decoded.Error());
    }
    auto* image = decoded.Value().get();
    const auto dpi = [&](const char* key) {
      const auto text = gdk_pixbuf_get_option(image, key);
      const auto value = text ? g_ascii_strtod(text, nullptr) : 0;
      return value > 0 && std::isfinite(value) ? value : 96.0;
    };
    const auto width = gdk_pixbuf_get_width(image);
    const auto height = gdk_pixbuf_get_height(image);
    const auto target = PlacePage({static_cast<float>(width * 72.0 / dpi("x-dpi")),
                                   static_cast<float>(height * 72.0 / dpi("y-dpi"))},
                                  geometry.printable_area, document.options.scaling);
    return DrawImage(context, image, geometry.printable_area, target);
  }
  return PrintResult<void>::Success();
}

PrintResult<void> RenderRasterPages(std::stop_token stop, const RasterPages& pages, Rect clip, cairo_t* context) {
  for (std::size_t index = 0; index < pages.page_ends.size(); ++index) {
    if (stop.stop_requested()) {
      return Failure<void>(PrintErrorCode::Cancelled, "PDF preparation stopped");
    }
    const auto page = pages.Page(index);
    const auto input = std::unique_ptr<GBytes, decltype(&g_bytes_unref)>(
        g_bytes_new_static(page.data(), page.size()), g_bytes_unref);
    const auto decoded = DecodeImage(input.get());
    if (!decoded.Succeeded()) {
      return Failure<void>(PrintErrorCode::RenderFailed, decoded.Error().message);
    }
    auto drawn = DrawImage(context, decoded.Value().get(), clip, pages.target);
    if (!drawn.Succeeded()) {
      return drawn;
    }
  }
  return PrintResult<void>::Success();
}

PrintResult<Bytes> RenderPdf(std::stop_token stop, Document document, PageGeometry geometry) {
  Bytes bytes;
  const auto surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>(
      cairo_pdf_surface_create_for_stream(AppendPdf, &bytes, geometry.paper_size.width, geometry.paper_size.height),
      cairo_surface_destroy);
  const auto context = std::unique_ptr<cairo_t, decltype(&cairo_destroy)>(cairo_create(surface.get()), cairo_destroy);
  const auto* pages = std::get_if<RasterPages>(&document.source);
  auto rendered = pages ? RenderRasterPages(stop, *pages, geometry.printable_area, context.get())
                        : RenderFile(stop, document, geometry, context.get());
  if (!rendered.Succeeded()) {
    return PrintResult<Bytes>::Failure(std::move(rendered).Error());
  }
  cairo_surface_finish(surface.get());
  if (cairo_status(context.get()) != CAIRO_STATUS_SUCCESS ||
      cairo_surface_status(surface.get()) != CAIRO_STATUS_SUCCESS || bytes.empty()) {
    return Failure<Bytes>(PrintErrorCode::RenderFailed, "Could not encode the print PDF");
  }
  return PrintResult<Bytes>::Success(std::move(bytes));
}

Task<PrintResult<Bytes>> BuildPdf(Document& document, PageGeometry geometry) {
  auto prepared = co_await PrepareRasterPages(document, geometry);
  if (!prepared.Succeeded()) {
    co_return PrintResult<Bytes>::Failure(std::move(prepared).Error());
  }
  WorkerSequence worker;
  co_return co_await worker.Run(RenderPdf, document, geometry);
}

using Stream = std::shared_ptr<GOutputStream>;
using StreamResult = PrintResult<Stream>;

Task<StreamResult> OpenOutput(WindowHandle owner, std::shared_ptr<GtkPrintDialog> dialog, Setup setup) {
  co_return co_await AwaitCallback<StreamResult>(
      [owner = std::move(owner), dialog, setup](CallbackCompletion<StreamResult> completion) -> std::function<void()> {
    GtkWindow* window = linux::GetPlatformWindow(owner);
    if (!window) {
      completion.Complete(Failure<Stream>(PrintErrorCode::Unavailable, "The originating print window has closed"));
      return {};
    }
    const auto cancellation = OwnObject(g_cancellable_new());
    gtk_print_dialog_print(dialog.get(), window, setup.get(), cancellation.get(),
        [](GObject* source, GAsyncResult* result, gpointer user) {
          std::unique_ptr<CallbackCompletion<StreamResult>> callback(
              static_cast<CallbackCompletion<StreamResult>*>(user));
          GError* raw = nullptr;
          auto* stream = gtk_print_dialog_print_finish(GTK_PRINT_DIALOG(source), result, &raw);
          const std::unique_ptr<GError, decltype(&g_error_free)> error(raw, g_error_free);
          if (stream) {
            callback->Complete(StreamResult::Success(OwnObject(stream)));
          } else if (WasCancelled(raw)) {
            callback->Complete(StreamResult::Success({}));
          } else {
            callback->Complete(Failure<Stream>(PrintErrorCode::PlatformFailure,
                                               Diagnostic(raw, "The system print destination could not open")));
          }
        }, new CallbackCompletion<StreamResult>(completion));
    return [cancellation] { g_cancellable_cancel(cancellation.get()); };
  });
}

Outcome WriteOutput(std::stop_token stop, Stream stream, Bytes bytes) {
  const auto cancellation = OwnObject(g_cancellable_new());
  std::stop_callback request_stop(stop, [&] { g_cancellable_cancel(cancellation.get()); });
  GError* raw = nullptr;
  const bool success = g_output_stream_write_all(stream.get(), bytes.data(), bytes.size(), nullptr,
                                                  cancellation.get(), &raw) &&
                       g_output_stream_close(stream.get(), cancellation.get(), &raw);
  const std::unique_ptr<GError, decltype(&g_error_free)> error(raw, g_error_free);
  return success ? Outcome::Success({SubmissionOutcome::Accepted, {}})
      : Failure<Submission>(PrintErrorCode::PlatformFailure, Diagnostic(raw, "The system print output failed"));
}

class LinuxBackend final : public Backend {
public:
  PrintCapabilities Capabilities() const override {
    return {.can_show_dialog = true, .can_enumerate_printers = true, .can_submit_directly = true};
  }

  Task<PrintResult<std::vector<Printer>>> EnumerateAsync() override {
    auto queues = co_await RunWorker(EnumerateQueues);
    if (!queues.Succeeded()) {
      co_return PrintResult<std::vector<Printer>>::Failure(std::move(queues).Error());
    }
    std::vector<Printer> result;
    for (auto& queue : queues.Value()) {
      result.push_back(MakePrinter(std::move(queue.id), std::move(queue.name)));
    }
    co_return PrintResult<std::vector<Printer>>::Success(std::move(result));
  }

  Task<PrintResult<PrinterCapabilities>> QueryAsync(std::string id) override {
    co_return co_await RunWorker(QueryQueue, std::move(id));
  }

  Task<Outcome> ShowAsync(WindowHandle owner, Document document) override {
    const auto dialog = OwnObject(CreateDialog(document.options));
    auto setup = co_await RunSetup(owner, dialog);
    if (!setup.Succeeded()) {
      co_return Outcome::Failure(std::move(setup).Error());
    }
    if (!setup.Value()) {
      co_return Outcome::Success({SubmissionOutcome::Cancelled, {}});
    }
    auto* settings = gtk_print_setup_get_print_settings(setup.Value().get());
    if (gtk_print_settings_get_print_pages(settings) != GTK_PRINT_PAGES_ALL ||
        gtk_print_settings_get_page_set(settings) != GTK_PAGE_SET_ALL) {
      co_return Failure<Submission>(PrintErrorCode::Unsupported,
          "Use the application page range for this print backend");
    }
    const auto geometry = SetupGeometry(setup.Value(), document.options.settings.margins);
    if (!geometry.Succeeded()) {
      co_return Outcome::Failure(geometry.Error());
    }
    auto pdf = co_await BuildPdf(document, geometry.Value());
    if (!pdf.Succeeded()) {
      co_return Outcome::Failure(std::move(pdf).Error());
    }
    auto output = co_await OpenOutput(std::move(owner), dialog, std::move(setup).Value());
    if (!output.Succeeded()) {
      co_return Outcome::Failure(std::move(output).Error());
    }
    if (!output.Value()) {
      co_return Outcome::Success({SubmissionOutcome::Cancelled, {}});
    }
    WorkerSequence worker;
    co_return co_await worker.Run(WriteOutput, std::move(output).Value(), std::move(pdf).Value());
  }

  Task<Outcome> SubmitAsync(std::string id, Document document) override {
    auto setup = co_await RunWorker(ConfigureQueue, id, document.options.settings);
    if (!setup.Succeeded()) {
      co_return Outcome::Failure(std::move(setup).Error());
    }
    auto pdf = co_await BuildPdf(document, setup.Value().geometry);
    if (!pdf.Succeeded()) {
      co_return Outcome::Failure(std::move(pdf).Error());
    }
    WorkerSequence worker;
    co_return co_await worker.Run(SendToQueue, std::move(id), document.options.title,
                                 std::move(setup).Value(), std::move(pdf).Value());
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<LinuxBackend>();
}

} // namespace huxerui::print::detail
