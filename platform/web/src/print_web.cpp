#include "../../../src/print_internal.h"

#include <emscripten.h>
#include <huxerui/resource.h>

#include <cstdint>
#include <locale>
#include <span>
#include <sstream>
#include <unordered_map>

namespace huxerui::print::detail {
namespace {

using Outcome = PrintResult<Submission>;

EM_JS(void, OpenFrame, (unsigned id, const char* document_html, int length, const void* pdf_bytes,
                       int pdf_size, const char* ranges_json, int actual, double x, double y, double w, double h), {
  const requests = Module.huxeruiPrintRequests || (Module.huxeruiPrintRequests = new Map());
  const request = { urls: [], frame: null, loading: null, reported: false };
  const prefix = UTF8ToString(document_html, length);
  const source = pdf_size ? HEAPU8.slice(pdf_bytes, pdf_bytes + pdf_size) : null;
  const ranges = pdf_size ? JSON.parse(UTF8ToString(ranges_json)) : [];
  requests.set(id, request);
  const alive = () => requests.get(id) === request;
  const finish = (state) => {
    if (alive() && !request.reported) {
      request.reported = true;
      Module._huxeruiPrintWebResult(id, state);
    }
  };
  request.close = () => {
    if (!alive()) return;
    requests.delete(id);
    request.frame?.remove();
    request.loading?.destroy().catch(() => {});
    for (const url of request.urls) URL.revokeObjectURL(url);
  };
  const readPdf = async () => {
    if (!Module.huxeruiPrintPdfModule) {
      const urls = ["pdf.min.mjs", "pdf.worker.min.mjs"].map(name => URL.createObjectURL(new Blob(
          [FS.readFile("/huxerui-print/" + name)], { type: "text/javascript" })));
      Module.huxeruiPrintPdfModule = import(urls[0]).then(api => {
        api.GlobalWorkerOptions.workerSrc = urls[1];
        URL.revokeObjectURL(urls[0]);
        return api;
      });
    }
    const api = await Module.huxeruiPrintPdfModule;
    if (!alive()) return "";
    request.loading = api.getDocument({
      data: source, isEvalSupported: false, useWasm: false, useSystemFonts: true, useWorkerFetch: false,
      CMapReaderFactory: class {
        async fetch({ name }) {
          if (!/^[A-Za-z0-9_-]+$/.test(name)) throw new Error("Invalid PDF character map name");
          return { cMapData: FS.readFile("/huxerui-print/cmaps/" + name + ".bcmap"), isCompressed: true };
        }
      }
    });
    const pdf = await request.loading.promise;
    const allowed = await pdf.getPermissions();
    if (allowed && !allowed.includes(api.PermissionFlag.PRINT) && !allowed.includes(api.PermissionFlag.PRINT_HIGH_QUALITY)) {
      finish(-2);
      request.close();
      return "";
    }
    if (ranges.some(range => range[1] > pdf.numPages)) {
      finish(-3);
      request.close();
      return "";
    }
    const markup = [];
    for (let page_number = 1; page_number <= pdf.numPages && alive(); ++page_number) {
      if (ranges.length && !ranges.some(range => range[0] <= page_number && range[1] >= page_number)) continue;
      const page = await pdf.getPage(page_number);
      const natural = page.getViewport({ scale: 1 });
      const fit = actual ? 1 : Math.min(w / natural.width, h / natural.height);
      const width = natural.width * fit;
      const height = natural.height * fit;
      const quality = allowed && !allowed.includes(api.PermissionFlag.PRINT_HIGH_QUALITY) ? 2 : 3;
      const renderScale = fit * Math.min(quality, Math.sqrt(8000000 / (width * height)));
      const viewport = page.getViewport({ scale: renderScale });
      const canvas = document.createElement("canvas");
      canvas.width = Math.max(1, Math.ceil(viewport.width));
      canvas.height = Math.max(1, Math.ceil(viewport.height));
      await page.render({ canvas, viewport, intent: "print", background: "#fff" }).promise;
      const blob = await new Promise(resolve => canvas.toBlob(resolve));
      canvas.width = canvas.height = 0;
      page.cleanup();
      if (!alive()) return "";
      if (!blob) throw new Error("Could not encode the printable PDF page");
      const url = URL.createObjectURL(blob);
      request.urls.push(url);
      markup.push('<section class="print-sheet"><div style="position:absolute;overflow:hidden;left:' + x +
          'pt;top:' + y + 'pt;width:' + w + 'pt;height:' + h + 'pt"><img style="position:absolute;left:' +
          (w - width) / 2 + 'pt;top:' + (h - height) / 2 + 'pt;width:' + width + 'pt;height:' + height +
          'pt" src="' + url + '"></div></section>');
    }
    await request.loading.destroy();
    request.loading = null;
    return markup.join("");
  };
  const open = async () => {
    let markup = prefix;
    try {
      if (source) markup += await readPdf();
    } catch {
      finish(-2);
      request.close();
      return;
    }
    if (!alive()) return;
    const frame = document.createElement("iframe");
    request.frame = frame;
    frame.setAttribute("aria-hidden", "true");
    Object.assign(frame.style, {
      position: "fixed", left: "-10000px", top: "0", width: "1px", height: "1px", border: "0"
    });
    frame.onload = async () => {
      frame.onload = null;
      try {
        const page = frame.contentWindow;
        const printable = frame.contentDocument;
        if (!page || !printable) {
          finish(0);
          request.close();
          return;
        }
        await printable.fonts?.ready;
        await Promise.all(Array.from(printable.images, image => image.decode()));
        if (!alive()) return;
        page.addEventListener("beforeprint", () => finish(1), { once: true });
        page.addEventListener("afterprint", () => {
          finish(1);
          request.close();
        }, { once: true });
        page.print();
        if (!request.reported) {
          finish(0);
          setTimeout(request.close, 1000);
        }
      } catch {
        finish(-1);
        request.close();
      }
    };
    frame.srcdoc = markup;
    document.body.appendChild(frame);
  };
  open();
});

EM_JS(void, CloseFrame, (unsigned id), {
  Module.huxeruiPrintRequests?.get(id)?.close();
});

std::unordered_map<unsigned, CallbackCompletion<Outcome>>& Requests() {
  static std::unordered_map<unsigned, CallbackCompletion<Outcome>> requests;
  return requests;
}

extern "C" EMSCRIPTEN_KEEPALIVE void huxeruiPrintWebResult(unsigned id, int state) {
  const auto found = Requests().find(id);
  if (found == Requests().end()) {
    return;
  }
  auto completion = found->second;
  Requests().erase(found);
  if (state >= 0) {
    completion.Complete(Outcome::Success({state == 1 ? SubmissionOutcome::FlowOpened : SubmissionOutcome::Unknown, {}}));
  } else if (state == -3) {
    completion.Complete(Failure<Submission>(PrintErrorCode::InvalidPageRange,
        "A selected page is outside the PDF"));
  } else if (state == -2) {
    completion.Complete(Failure<Submission>(PrintErrorCode::InvalidDocument,
        "The browser could not prepare the PDF for printing"));
  } else {
    completion.Complete(Failure<Submission>(PrintErrorCode::PlatformFailure, "The browser print flow could not start"));
  }
}

std::string EscapeMarkup(std::string_view text) {
  std::string result;
  for (const char ch : text) {
    switch (ch) {
      case '&': result += "&amp;"; break;
      case '<': result += "&lt;"; break;
      case '>': result += "&gt;"; break;
      case '"': result += "&quot;"; break;
      case '\'': result += "&#39;"; break;
      default: result.push_back(ch); break;
    }
  }
  return result;
}

std::string Base64(std::span<const std::byte> bytes) {
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string result;
  result.reserve((bytes.size() + 2) / 3 * 4);
  for (std::size_t index = 0; index < bytes.size(); index += 3) {
    const auto a = std::to_integer<unsigned>(bytes[index]);
    const unsigned b = index + 1 < bytes.size() ? std::to_integer<unsigned>(bytes[index + 1]) : 0;
    const unsigned c = index + 2 < bytes.size() ? std::to_integer<unsigned>(bytes[index + 2]) : 0;
    result.push_back(alphabet[a >> 2]);
    result.push_back(alphabet[((a & 3) << 4) | (b >> 4)]);
    result.push_back(index + 1 < bytes.size() ? alphabet[((b & 15) << 2) | (c >> 6)] : '=');
    result.push_back(index + 2 < bytes.size() ? alphabet[c & 63] : '=');
  }
  return result;
}

void SvgRectAttributes(std::ostream& out, Rect rect) {
  out << " x=\"" << rect.x << "\" y=\"" << rect.y << "\" width=\"" << rect.width
      << "\" height=\"" << rect.height << "\"";
}

PrintResult<std::string> PrepareWebImage(const Document& document, PageGeometry geometry) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << "<!doctype html><meta charset=\"utf-8\"><title>" << EscapeMarkup(document.options.title) << "</title>";
  out << "<style>@page{size:" << geometry.paper_size.width << "pt " << geometry.paper_size.height
      << "pt;margin:0}html,body{margin:0}svg{display:block;overflow:hidden}</style>";
  const auto pages = SelectPages(1, document.options.pages);
  if (!pages.Succeeded()) {
    return PrintResult<std::string>::Failure(pages.Error());
  }
  const auto& file = std::get<FileSnapshot>(document.source);
  ImageAsset image;
  try {
    image = ImageAsset::CopyEncoded(*file.bytes);
  } catch (const std::exception& error) {
    return Failure<std::string>(PrintErrorCode::InvalidDocument, error.what());
  }
  out << "<svg xmlns=\"http://www.w3.org/2000/svg\" class=\"sheet\" width=\""
      << geometry.paper_size.width << "pt\" height=\"" << geometry.paper_size.height
      << "pt\" viewBox=\"0 0 " << geometry.paper_size.width << ' ' << geometry.paper_size.height << "\">";
  const auto size = image.IntrinsicSize();
  const auto dpi = ImageDpi(file);
  const auto target = PlacePage({size.width * 72.0F / dpi.width, size.height * 72.0F / dpi.height},
                                geometry.printable_area, document.options.scaling);
  out << "<defs><clipPath id=\"image-area\"><rect";
  SvgRectAttributes(out, geometry.printable_area);
  out << "/></clipPath></defs><image clip-path=\"url(#image-area)\" preserveAspectRatio=\"none\"";
  SvgRectAttributes(out, target);
  out << " href=\"data:" << image.MimeType() << ";base64," << Base64(image.EncodedBytes()) << "\"/></svg>";
  return PrintResult<std::string>::Success(std::move(out).str());
}

void BeginSheets(std::ostream& out, std::string_view title, Size paper) {
  out << "<!doctype html><meta charset=\"utf-8\"><title>" << EscapeMarkup(title)
      << "</title><style>@page{margin:0;size:" << paper.width << "pt " << paper.height
      << "pt}html,body{margin:0}.print-sheet{position:relative;overflow:hidden;break-after:page;width:" << paper.width
      << "pt;height:" << paper.height << "pt}.print-sheet:last-child{break-after:auto}</style>";
}

std::string RasterMarkup(std::string_view title, const RasterPages& pages, Size paper) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  BeginSheets(out, title, paper);
  for (std::size_t index = 0; index < pages.page_ends.size(); ++index) {
    out << "<section class=\"print-sheet\"><img alt=\"\" style=\"display:block;width:100%;height:100%\""
        << " src=\"data:image/png;base64," << Base64(pages.Page(index)) << "\"></section>";
  }
  return std::move(out).str();
}

Task<Outcome> OpenPrintFlow(std::string html, std::shared_ptr<const Bytes> pdf, const PrintOptions& options,
                           PageGeometry geometry) {
  std::string ranges = "[";
  for (const auto& range : options.pages) {
    if (ranges.size() > 1) ranges += ',';
    ranges += '[' + std::to_string(range.first) + ',' + std::to_string(range.last) + ']';
  }
  ranges += ']';
  co_return co_await AwaitCallback<Outcome>(
      [html = std::move(html), pdf = std::move(pdf), ranges = std::move(ranges), scaling = options.scaling, geometry](
          CallbackCompletion<Outcome> completion) -> std::function<void()> {
    static unsigned next_id = 0;
    const auto id = ++next_id;
    Requests().emplace(id, completion);
    const auto area = geometry.printable_area;
    OpenFrame(id, html.data(), static_cast<int>(html.size()), pdf ? pdf->data() : nullptr,
              pdf ? static_cast<int>(pdf->size()) : 0, ranges.c_str(), scaling == Scaling::ActualSize,
              area.x, area.y, area.width, area.height);
    return [id] {
      Requests().erase(id);
      CloseFrame(id);
    };
  });
}

class WebBackend final : public Backend {
public:
  PrintCapabilities Capabilities() const override {
    return {.can_show_dialog = true};
  }

  Task<Outcome> ShowAsync(WindowHandle owner, Document document) override {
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
    if (const auto* pages = std::get_if<RasterPages>(&document.source)) {
      co_return co_await OpenPrintFlow(RasterMarkup(document.options.title, *pages, geometry.Value().paper_size),
                                       {}, document.options, geometry.Value());
    }
    const auto& file = std::get<FileSnapshot>(document.source);
    if (file.format == FileFormat::Pdf) {
#if defined(HUXERUI_PRINT_HAVE_PDFJS)
      std::ostringstream markup;
      markup.imbue(std::locale::classic());
      BeginSheets(markup, document.options.title, geometry.Value().paper_size);
      co_return co_await OpenPrintFlow(std::move(markup).str(), file.bytes, document.options, geometry.Value());
#else
      co_return Failure<Submission>(PrintErrorCode::UnsupportedFormat, "This web build does not include PDF.js");
#endif
    }
    auto html = PrepareWebImage(document, geometry.Value());
    if (!html.Succeeded()) {
      co_return Outcome::Failure(std::move(html).Error());
    }
    co_return co_await OpenPrintFlow(std::move(html).Value(), {}, document.options, geometry.Value());
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<WebBackend>();
}

} // namespace huxerui::print::detail
