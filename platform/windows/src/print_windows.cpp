#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <commdlg.h>
#include <wincodec.h>
#include <winspool.h>

#if __has_include(<winrt/Windows.Data.Pdf.h>)
#include <winrt/Windows.Data.Pdf.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#define HUXERUI_PRINT_WINRT_PDF 1
#endif

#if defined(HUXERUI_PRINT_WINRT_PDF) && __has_include(<winrt/Windows.Graphics.Printing.h>) && \
    __has_include(<DocumentSource.h>) && __has_include(<windows.data.pdf.interop.h>)
#include <d2d1_1.h>
#include <d3d11.h>
#include <DocumentSource.h>
#include <PrintPreview.h>
#include <printmanagerinterop.h>
#include <roapi.h>
#include <windows.data.pdf.interop.h>
#include <winrt/Windows.Graphics.Printing.h>
#define HUXERUI_PRINT_WINRT_DIALOG 1
#endif

#include "../../../src/print_internal.h"

#include <huxerui/windows/platform_registry.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstring>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <type_traits>
#include <utility>

namespace huxerui::print::detail {
namespace {

using Outcome = PrintResult<Submission>;

std::wstring Wide(std::string_view value) {
  const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
  std::wstring result(size, L'\0');
  if (size) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), size);
  return result;
}

std::string Utf8(std::wstring_view value) {
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
  std::string result(size, '\0');
  if (size) WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
  return result;
}

std::string WithError(std::string message, DWORD error = GetLastError()) {
  return message + " (Win32 " + std::to_string(error) + ")";
}

struct CloseQueue {
  void operator()(HANDLE handle) const { ClosePrinter(handle); }
};
using Queue = std::unique_ptr<void, CloseQueue>;

Queue OpenQueue(std::wstring name) {
  HANDLE handle = nullptr;
  (void)OpenPrinterW(name.data(), &handle, nullptr);
  return Queue(handle);
}

struct DeleteDevice {
  void operator()(HDC dc) const { DeleteDC(dc); }
};
using Device = std::unique_ptr<std::remove_pointer_t<HDC>, DeleteDevice>;

struct FreeGlobal {
  void operator()(HGLOBAL handle) const { GlobalFree(handle); }
};
using Global = std::unique_ptr<std::remove_pointer_t<HGLOBAL>, FreeGlobal>;

struct Apartment {
  const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};

template<class T> struct ReleaseInterface {
  void operator()(T* object) const { object->Release(); }
};
template<class T> using Com = std::unique_ptr<T, ReleaseInterface<T>>;

struct Destination {
  std::wstring name;
  std::wstring port;
  std::wstring label;
  std::vector<std::byte> devmode;
};

PrintResult<Destination> OpenDestination(std::wstring name) {
  const auto queue = OpenQueue(name);
  if (!queue) return Failure<Destination>(PrintErrorCode::Unavailable, WithError("The printer is unavailable"));
  DWORD size = 0;
  GetPrinterW(queue.get(), 2, nullptr, 0, &size);
  std::vector<BYTE> info(size);
  if (!size || !GetPrinterW(queue.get(), 2, info.data(), size, &size)) {
    return Failure<Destination>(PrintErrorCode::PlatformFailure, WithError("Could not query the printer"));
  }
  const auto* printer = reinterpret_cast<const PRINTER_INFO_2W*>(info.data());
  const auto required = DocumentPropertiesW(nullptr, queue.get(), name.data(), nullptr, nullptr, 0);
  if (required <= 0) return Failure<Destination>(PrintErrorCode::PlatformFailure, WithError("Could not obtain printer defaults"));
  Destination result{name, printer->pPortName ? printer->pPortName : L"",
      printer->pPrinterName ? printer->pPrinterName : name, std::vector<std::byte>(required)};
  auto* mode = reinterpret_cast<DEVMODEW*>(result.devmode.data());
  if (DocumentPropertiesW(nullptr, queue.get(), name.data(), mode, nullptr, DM_OUT_BUFFER) != IDOK) {
    return Failure<Destination>(PrintErrorCode::PlatformFailure, WithError("Could not obtain printer defaults"));
  }
  return PrintResult<Destination>::Success(std::move(result));
}

struct Media {
  WORD id;
  std::wstring name;
  Size size;
};

std::vector<Media> PaperList(const Destination& dest) {
  const auto query = [&](WORD kind, wchar_t* output) {
    return DeviceCapabilitiesW(dest.name.c_str(), dest.port.c_str(), kind, output,
        reinterpret_cast<const DEVMODEW*>(dest.devmode.data()));
  };
  const int count = query(DC_PAPERS, nullptr);
  if (count <= 0 || count != query(DC_PAPERSIZE, nullptr) || count != query(DC_PAPERNAMES, nullptr)) return {};
  std::vector<WORD> ids(count);
  std::vector<POINT> sizes(count);
  std::vector<std::array<wchar_t, 64>> names(count);
  if (query(DC_PAPERS, reinterpret_cast<wchar_t*>(ids.data())) != count ||
      query(DC_PAPERSIZE, reinterpret_cast<wchar_t*>(sizes.data())) != count ||
      query(DC_PAPERNAMES, names.front().data()) != count) return {};
  std::vector<Media> result;
  constexpr float points_per_unit = 72.0F / 254.0F;
  for (int i = 0; i < count; ++i) {
    const auto& size = sizes[i];
    const auto end = std::find(names[i].begin(), names[i].end(), L'\0');
    result.push_back({ids[i], std::wstring(names[i].begin(), end),
        {std::min(size.x, size.y) * points_per_unit, std::max(size.x, size.y) * points_per_unit}});
  }
  return result;
}

PrintResult<PrinterCapabilities> Query(std::wstring name) {
  const auto opened = OpenDestination(std::move(name));
  if (!opened.Succeeded()) return PrintResult<PrinterCapabilities>::Failure(opened.Error());
  const auto& dest = opened.Value();
  PrinterCapabilities result;
  for (const auto& media : PaperList(dest)) {
    if (!result.papers) result.papers.emplace();
    result.papers->push_back({Utf8(media.name), media.size});
  }
  const auto capability = [&](WORD item) {
    return DeviceCapabilitiesW(dest.name.c_str(), dest.port.c_str(), item, nullptr, nullptr);
  };
  result.orientations = capability(DC_ORIENTATION) > 0 ? std::vector{Orientation::Portrait, Orientation::Landscape}
                                                       : std::vector{Orientation::Portrait};
  result.duplex_modes = capability(DC_DUPLEX) == 1 ? std::vector{Duplex::Simplex, Duplex::LongEdge, Duplex::ShortEdge}
                                                 : std::vector{Duplex::Simplex};
  result.color_modes = capability(DC_COLORDEVICE) == 1 ? std::vector{ColorMode::Grayscale, ColorMode::Color}
                                                      : std::vector{ColorMode::Grayscale};
  const auto copies = capability(DC_COPIES);
  if (copies > 0) result.max_copies = static_cast<std::size_t>(copies);
  return PrintResult<PrinterCapabilities>::Success(std::move(result));
}

PrintResult<std::vector<std::wstring>> Enumerate() {
  constexpr DWORD flags = PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS;
  DWORD required = 0, count = 0;
  EnumPrintersW(flags, nullptr, 4, nullptr, 0, &required, &count);
  std::vector<std::wstring> result;
  if (required == 0) return PrintResult<std::vector<std::wstring>>::Success(std::move(result));
  std::vector<BYTE> data(required);
  if (!EnumPrintersW(flags, nullptr, 4, data.data(), required, &required, &count)) {
    return Failure<std::vector<std::wstring>>(PrintErrorCode::PlatformFailure, WithError("Could not list printers"));
  }
  const auto* printers = reinterpret_cast<const PRINTER_INFO_4W*>(data.data());
  for (DWORD index = 0; index < count; ++index) {
    if (printers[index].pPrinterName) result.emplace_back(printers[index].pPrinterName);
  }
  return PrintResult<std::vector<std::wstring>>::Success(std::move(result));
}

short Sides(Duplex value) {
  return value == Duplex::LongEdge ? DMDUP_VERTICAL : value == Duplex::ShortEdge ? DMDUP_HORIZONTAL : DMDUP_SIMPLEX;
}

bool Configure(Destination& dest, const PrintSettings& settings, bool strict) {
  auto* mode = reinterpret_cast<DEVMODEW*>(dest.devmode.data());
  const auto capabilities = [&](WORD value) {
    return DeviceCapabilitiesW(dest.name.c_str(), dest.port.c_str(), value, nullptr, mode);
  };
  if (settings.paper_size) {
    const auto papers = PaperList(dest);
    const auto matches = [&](const Media& paper) {
      return std::abs(paper.size.width - settings.paper_size->width) <= .5F &&
             std::abs(paper.size.height - settings.paper_size->height) <= .5F;
    };
    const auto found = std::find_if(papers.begin(), papers.end(), matches);
    if (found != papers.end()) {
      mode->dmPaperSize = static_cast<short>(found->id);
      mode->dmFields = (mode->dmFields | DM_PAPERSIZE) & ~(DM_PAPERWIDTH | DM_PAPERLENGTH);
    } else if (strict) return false;
  }
  if (settings.orientation) {
    if (strict && *settings.orientation == Orientation::Landscape && capabilities(DC_ORIENTATION) <= 0) return false;
    mode->dmFields |= DM_ORIENTATION;
    mode->dmOrientation = *settings.orientation == Orientation::Landscape ? DMORIENT_LANDSCAPE : DMORIENT_PORTRAIT;
  }
  if (settings.copies) {
    if (strict && (*settings.copies > SHRT_MAX ||
        (*settings.copies > 1 && capabilities(DC_COPIES) < static_cast<int>(*settings.copies)))) return false;
    mode->dmFields |= DM_COPIES;
    mode->dmCopies = static_cast<short>(std::min<std::size_t>(*settings.copies, SHRT_MAX));
  }
  if (settings.duplex) {
    if (strict && *settings.duplex != Duplex::Simplex && capabilities(DC_DUPLEX) != 1) return false;
    mode->dmFields |= DM_DUPLEX;
    mode->dmDuplex = Sides(*settings.duplex);
  }
  if (settings.color) {
    if (strict && *settings.color == ColorMode::Color && capabilities(DC_COLORDEVICE) != 1) return false;
    mode->dmFields |= DM_COLOR;
    mode->dmColor = *settings.color == ColorMode::Color ? DMCOLOR_COLOR : DMCOLOR_MONOCHROME;
  }
  return true;
}

struct PrintDevice {
  Device dc;
  std::wstring name;
  Orientation orientation;
};

PrintResult<PrintDevice> DeviceFor(std::wstring name, PrintSettings settings) {
  auto opened = OpenDestination(std::move(name));
  if (!opened.Succeeded()) return PrintResult<PrintDevice>::Failure(std::move(opened).Error());
  auto& dest = opened.Value();
  if (!Configure(dest, settings, true)) {
    return Failure<PrintDevice>(PrintErrorCode::Unsupported, "The printer cannot honor the requested settings");
  }
  auto* mode = reinterpret_cast<DEVMODEW*>(dest.devmode.data());
  const auto queue = OpenQueue(dest.name);
  if (!queue || DocumentPropertiesW(nullptr, queue.get(), dest.name.data(), mode, mode, DM_IN_BUFFER | DM_OUT_BUFFER) != IDOK) {
    return Failure<PrintDevice>(PrintErrorCode::PlatformFailure, WithError("The printer did not validate its settings"));
  }
  if ((settings.orientation && (*settings.orientation == Orientation::Landscape) != (mode->dmOrientation == DMORIENT_LANDSCAPE)) ||
      (settings.copies && *settings.copies != static_cast<std::size_t>(mode->dmCopies)) ||
      (settings.duplex && Sides(*settings.duplex) != mode->dmDuplex) ||
      (settings.color && (*settings.color == ColorMode::Color) != (mode->dmColor == DMCOLOR_COLOR))) {
    return Failure<PrintDevice>(PrintErrorCode::Unsupported, "The driver replaced a required print setting");
  }
  if (settings.paper_size) {
    const auto papers = PaperList(dest);
    const auto selected = std::find_if(papers.begin(), papers.end(), [&](const Media& paper) {
      return paper.id == static_cast<WORD>(mode->dmPaperSize);
    });
    if (selected == papers.end() || std::abs(selected->size.width - settings.paper_size->width) > .5F ||
        std::abs(selected->size.height - settings.paper_size->height) > .5F) {
      return Failure<PrintDevice>(PrintErrorCode::Unsupported, "The driver replaced the requested paper size");
    }
  }
  Device dc(CreateDCW(L"WINSPOOL", dest.name.c_str(), nullptr, mode));
  if (!dc) return Failure<PrintDevice>(PrintErrorCode::Unavailable, WithError("The printer device could not open"));
  return PrintResult<PrintDevice>::Success({std::move(dc), std::move(dest.name),
      mode->dmOrientation == DMORIENT_LANDSCAPE ? Orientation::Landscape : Orientation::Portrait});
}

PrintResult<PrintDevice> Dialog(HWND parent, const PrintSettings& settings, Destination defaults) {
  PRINTDLGEXW dialog{};
  dialog.lStructSize = sizeof(dialog);
  dialog.hwndOwner = parent;
  dialog.Flags = PD_RETURNDC | PD_USEDEVMODECOPIESANDCOLLATE | PD_NOSELECTION | PD_NOCURRENTPAGE |
                 PD_NOPAGENUMS | PD_DISABLEPRINTTOFILE;
  dialog.nStartPage = START_PAGE_GENERAL;
  if (!defaults.devmode.empty() && Configure(defaults, settings, false)) {
    dialog.hDevMode = GlobalAlloc(GMEM_MOVEABLE, defaults.devmode.size());
    if (auto* data = GlobalLock(dialog.hDevMode)) {
      std::memcpy(data, defaults.devmode.data(), defaults.devmode.size());
      GlobalUnlock(dialog.hDevMode);
    }
  }
  const auto result = PrintDlgExW(&dialog);
  const Global devmode(dialog.hDevMode);
  const Global names(dialog.hDevNames);
  Device dc(dialog.hDC);
  if (FAILED(result)) {
    return Failure<PrintDevice>(PrintErrorCode::PlatformFailure, WithError("The system print dialog failed", result));
  }
  if (dialog.dwResultAction != PD_RESULT_PRINT) {
    return PrintResult<PrintDevice>::Success({});
  }
  if (!dc) return Failure<PrintDevice>(PrintErrorCode::Unavailable, "The dialog did not return a destination device");
  const auto* name_data = static_cast<const DEVNAMES*>(GlobalLock(names.get()));
  if (!name_data) return Failure<PrintDevice>(PrintErrorCode::Unavailable, "The dialog did not return a destination name");
  std::wstring name(reinterpret_cast<const wchar_t*>(name_data) + name_data->wDeviceOffset);
  GlobalUnlock(names.get());
  const auto* mode = static_cast<const DEVMODEW*>(GlobalLock(devmode.get()));
  const auto orientation = mode && mode->dmOrientation == DMORIENT_LANDSCAPE ? Orientation::Landscape : Orientation::Portrait;
  if (mode) GlobalUnlock(devmode.get());
  return PrintResult<PrintDevice>::Success({std::move(dc), std::move(name), orientation});
}

Destination DefaultDestination() {
  DWORD length = 0;
  GetDefaultPrinterW(nullptr, &length);
  if (length == 0) return {};
  std::wstring name(length, L'\0');
  if (!GetDefaultPrinterW(name.data(), &length)) return {};
  name.resize(length - 1);
  auto opened = OpenDestination(std::move(name));
  return opened.Succeeded() ? std::move(opened).Value() : Destination{};
}

PrintResult<PageGeometry> Geometry(const PrintDevice& device, const std::optional<Margins>& margins) {
  const auto dc = device.dc.get();
  const float x = 72.0F / GetDeviceCaps(dc, LOGPIXELSX);
  const float y = 72.0F / GetDeviceCaps(dc, LOGPIXELSY);
  return ResolveGeometry({GetDeviceCaps(dc, PHYSICALWIDTH) * x, GetDeviceCaps(dc, PHYSICALHEIGHT) * y},
      {GetDeviceCaps(dc, PHYSICALOFFSETX) * x, GetDeviceCaps(dc, PHYSICALOFFSETY) * y,
       GetDeviceCaps(dc, HORZRES) * x, GetDeviceCaps(dc, VERTRES) * y}, device.orientation, margins);
}

PrintResult<JobStatus> QueryJob(std::wstring name, DWORD id) {
  const auto queue = OpenQueue(std::move(name));
  if (!queue) return Failure<JobStatus>(PrintErrorCode::Unavailable, WithError("The print queue is unavailable"));
  DWORD required = 0;
  GetJobW(queue.get(), id, 1, nullptr, 0, &required);
  if (required == 0) return PrintResult<JobStatus>::Success(JobStatus::Unknown);
  std::vector<BYTE> data(required);
  if (!GetJobW(queue.get(), id, 1, data.data(), required, &required)) {
    return Failure<JobStatus>(PrintErrorCode::PlatformFailure, WithError("Could not query the print job"));
  }
  const auto state = reinterpret_cast<const JOB_INFO_1W*>(data.data())->Status;
  const auto result = state & JOB_STATUS_DELETED ? JobStatus::Cancelled
      : state & (JOB_STATUS_PRINTED | JOB_STATUS_COMPLETE) ? JobStatus::Completed
      : state & (JOB_STATUS_OFFLINE | JOB_STATUS_PAUSED | JOB_STATUS_PAPEROUT | JOB_STATUS_USER_INTERVENTION)
          ? JobStatus::Blocked
      : state & JOB_STATUS_ERROR ? JobStatus::Failed : state & JOB_STATUS_PRINTING ? JobStatus::Printing : JobStatus::Queued;
  return PrintResult<JobStatus>::Success(result);
}

PrintResult<void> CancelJob(std::wstring name, DWORD id) {
  const auto queue = OpenQueue(std::move(name));
  if (!queue || !SetJobW(queue.get(), id, 0, nullptr, JOB_CONTROL_CANCEL)) {
    return Failure<void>(PrintErrorCode::PlatformFailure, WithError("Could not cancel the print job"));
  }
  return PrintResult<void>::Success();
}

struct Raster {
  int width;
  int height;
  Bytes bgra;
};

PrintResult<Raster> Decode(IWICImagingFactory* factory, std::span<const std::byte> bytes) {
  IWICStream* input = nullptr;
  if (FAILED(factory->CreateStream(&input))) {
    return Failure<Raster>(PrintErrorCode::RenderFailed, "Could not create a Windows image stream");
  }
  const Com<IWICStream> stream(input);
  IWICBitmapDecoder* decoded = nullptr;
  if (FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<std::byte*>(bytes.data())),
                                          static_cast<DWORD>(bytes.size()))) ||
      FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoded))) {
    return Failure<Raster>(PrintErrorCode::InvalidDocument, "The source image could not be decoded");
  }
  const Com<IWICBitmapDecoder> decoder(decoded);
  IWICBitmapFrameDecode* frame_value = nullptr;
  IWICFormatConverter* converter_value = nullptr;
  if (FAILED(decoder->GetFrame(0, &frame_value))) {
    return Failure<Raster>(PrintErrorCode::InvalidDocument, "The source image has no frame");
  }
  const Com<IWICBitmapFrameDecode> frame(frame_value);
  UINT width = 0, height = 0;
  if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
      static_cast<std::size_t>(width) * height > 64'000'000 || FAILED(factory->CreateFormatConverter(&converter_value))) {
    return Failure<Raster>(PrintErrorCode::RenderFailed, "The source image has unsupported dimensions");
  }
  const Com<IWICFormatConverter> converter(converter_value);
  if (FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr,
                                   0, WICBitmapPaletteTypeMedianCut))) {
    return Failure<Raster>(PrintErrorCode::RenderFailed, "Could not convert the image pixels");
  }
  Raster result{static_cast<int>(width), static_cast<int>(height), Bytes(width * height * 4)};
  if (FAILED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(result.bgra.size()),
                                  reinterpret_cast<BYTE*>(result.bgra.data())))) {
    return Failure<Raster>(PrintErrorCode::RenderFailed, "Could not copy the image pixels");
  }
  auto* data = reinterpret_cast<unsigned char*>(result.bgra.data());
  for (std::size_t i = 0; i < result.bgra.size(); i += 4) {
    const unsigned alpha = data[i + 3];
    for (int channel = 0; channel < 3; ++channel) {
      data[i + channel] = static_cast<unsigned char>((data[i + channel] * alpha + 255 * (255 - alpha)) / 255);
    }
  }
  return PrintResult<Raster>::Success(std::move(result));
}

bool DrawRaster(HDC dc, const Raster& raster, Rect target) {
  if (std::max({std::abs(target.x), std::abs(target.y), target.width, target.height}) >=
      static_cast<float>(INT_MAX)) {
    return false;
  }
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = raster.width;
  info.bmiHeader.biHeight = -raster.height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  SetStretchBltMode(dc, HALFTONE);
  return StretchDIBits(dc, std::lround(target.x), std::lround(target.y), std::lround(target.width),
      std::lround(target.height), 0, 0, raster.width, raster.height, raster.bgra.data(), &info,
      DIB_RGB_COLORS, SRCCOPY) != static_cast<int>(GDI_ERROR);
}

RECT WinRect(Rect rect) {
  return {std::lround(rect.x), std::lround(rect.y), std::lround(rect.x + rect.width), std::lround(rect.y + rect.height)};
}

#if defined(HUXERUI_PRINT_WINRT_PDF)
using winrt::Windows::Data::Pdf::PdfDocument;
using winrt::Windows::Data::Pdf::PdfPage;
using winrt::Windows::Data::Pdf::PdfPageRenderOptions;
using winrt::Windows::Storage::Streams::DataReader;
using winrt::Windows::Storage::Streams::DataWriter;
using winrt::Windows::Storage::Streams::InMemoryRandomAccessStream;

PdfDocument OpenPdf(const Bytes& bytes) {
  InMemoryRandomAccessStream stream;
  DataWriter writer(stream);
  const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes.data());
  writer.WriteBytes(winrt::array_view<const std::uint8_t>(begin, begin + bytes.size()));
  writer.StoreAsync().get();
  writer.DetachStream();
  stream.Seek(0);
  return PdfDocument::LoadFromStreamAsync(stream).get();
}

PrintResult<Raster> RasterizePdf(IWICImagingFactory* factory, const PdfPage& page, Rect target) {
  const auto scale = std::min(3.0, std::sqrt(8000000.0 / (target.width * target.height)));
  PdfPageRenderOptions options;
  options.DestinationWidth(static_cast<unsigned>(std::max(1.0, std::round(target.width * scale))));
  options.DestinationHeight(static_cast<unsigned>(std::max(1.0, std::round(target.height * scale))));
  InMemoryRandomAccessStream image;
  page.RenderToStreamAsync(image, options).get();
  DataReader reader(image.GetInputStreamAt(0));
  const auto length = static_cast<unsigned>(image.Size());
  if (reader.LoadAsync(length).get() != length) {
    return Failure<Raster>(PrintErrorCode::RenderFailed, "Could not read a rasterized PDF page");
  }
  Bytes bytes(length);
  auto* begin = reinterpret_cast<std::uint8_t*>(bytes.data());
  reader.ReadBytes(winrt::array_view<std::uint8_t>(begin, begin + bytes.size()));
  return Decode(factory, bytes);
}
#endif

#if defined(HUXERUI_PRINT_WINRT_DIALOG)

namespace printing = winrt::Windows::Graphics::Printing;
using NativeOutcome = std::optional<Outcome>;

struct NativeContent {
  Document document;
  std::optional<Raster> image;
  PdfDocument pdf{nullptr};
  std::vector<std::size_t> selected;
  winrt::com_ptr<ID2D1Device> graphics;
  winrt::com_ptr<IWICImagingFactory> imaging;
  winrt::com_ptr<IPdfRendererNative> pdf_renderer;
};

PrintResult<NativeContent> OpenNativeContent(Document document) {
  using Result = PrintResult<NativeContent>;
  const Apartment apartment;
  if (FAILED(apartment.result)) {
    return Failure<NativeContent>(PrintErrorCode::PlatformFailure, "Could not initialize Windows printing");
  }

  document.dialog_lease.reset();
  NativeContent content{std::move(document)};
  try {
    winrt::com_ptr<ID3D11Device> device;
    auto create_device = [&](D3D_DRIVER_TYPE driver) {
      return D3D11CreateDevice(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
          nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr);
    };
    if (FAILED(create_device(D3D_DRIVER_TYPE_HARDWARE))) {
      winrt::check_hresult(create_device(D3D_DRIVER_TYPE_WARP));
    }
    const auto dxgi = device.as<IDXGIDevice>();
    winrt::com_ptr<ID2D1Factory1> factory;
    winrt::check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1),
        nullptr, factory.put_void()));
    winrt::check_hresult(factory->CreateDevice(dxgi.get(), content.graphics.put()));
    winrt::check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        __uuidof(IWICImagingFactory), content.imaging.put_void()));

    if (const auto* file = std::get_if<FileSnapshot>(&content.document.source)) {
      std::size_t count = 1;
      if (file->format == FileFormat::Pdf) {
        try {
          content.pdf = OpenPdf(*file->bytes);
          count = content.pdf.PageCount();
        } catch (const winrt::hresult_error& error) {
          return Failure<NativeContent>(PrintErrorCode::InvalidDocument, winrt::to_string(error.message()));
        }
        winrt::check_hresult(PdfCreateRenderer(dxgi.get(), content.pdf_renderer.put()));
      } else {
        auto image = Decode(content.imaging.get(), *file->bytes);
        if (!image.Succeeded()) return Result::Failure(std::move(image).Error());
        content.image = std::move(image).Value();
        winrt::com_ptr<ID2D1DeviceContext> context;
        winrt::check_hresult(content.graphics->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, context.put()));
        if (static_cast<UINT32>(std::max(content.image->width, content.image->height)) > context->GetMaximumBitmapSize()) {
          return Failure<NativeContent>(PrintErrorCode::PlatformFailure, "The image exceeds the native preview texture limits");
        }
      }
      auto selected = SelectPages(count, content.document.options.pages);
      if (!selected.Succeeded()) return Result::Failure(std::move(selected).Error());
      content.selected = std::move(selected).Value();
    }
    return Result::Success(std::move(content));
  } catch (const winrt::hresult_error& error) {
    return Failure<NativeContent>(PrintErrorCode::PlatformFailure, winrt::to_string(error.message()));
  }
}

constexpr float dips_per_point = 96.0F / 72.0F;

D2D1_RECT_F D2DRect(Rect rect) {
  return D2D1::RectF(rect.x, rect.y, rect.x + rect.width, rect.y + rect.height);
}

void DrawBitmap(ID2D1DeviceContext& context, Size size, std::span<const std::byte> pixels,
                D2D1_PIXEL_FORMAT format, Rect target) {
  winrt::com_ptr<ID2D1Bitmap1> bitmap;
  const auto width = static_cast<UINT32>(size.width);
  winrt::check_hresult(context.CreateBitmap(D2D1::SizeU(width, static_cast<UINT32>(size.height)),
      pixels.data(), width * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, format, 96, 96), bitmap.put()));
  const auto destination = D2DRect(target);
  context.DrawBitmap(bitmap.get(), &destination, 1, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
}

class NativePrintSource : public winrt::implements<NativePrintSource, printing::IPrintDocumentSource,
                                                       IPrintDocumentPageSource, IPrintPreviewPageCollection> {
public:
  NativePrintSource(NativeContent content, TaskScope scope, float display_dpi)
      : content_(std::move(content)), scope_(std::move(scope)), display_dpi_(display_dpi) {}

  HRESULT STDMETHODCALLTYPE GetPreviewPageCollection(IPrintDocumentPackageTarget* package,
      IPrintPreviewPageCollection** collection) noexcept final {
    if (!package || !collection) return E_POINTER;
    *collection = nullptr;
    try {
      winrt::com_ptr<IPrintPreviewDxgiPackageTarget> target;
      winrt::check_hresult(package->GetPackageTarget(ID_PREVIEWPACKAGETARGET_DXGI,
          __uuidof(IPrintPreviewDxgiPackageTarget), target.put_void()));
      winrt::com_ptr<IPrintPreviewDxgiPackageTarget> previous;
      {
        std::scoped_lock lock(preview_mutex_);
        if (stopped_) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        previous = std::exchange(preview_, std::move(target));
      }
      return QueryInterface(__uuidof(IPrintPreviewPageCollection), reinterpret_cast<void**>(collection));
    } catch (...) {
      return winrt::to_hresult();
    }
  }

  HRESULT STDMETHODCALLTYPE Paginate(UINT32, ::IInspectable* options) noexcept final {
    return Post([options = CopyOptions(options)](NativePrintSource& source) {
      const auto target = source.PreviewTarget();
      if (!target) return;
      try {
        source.UpdateLayout(options);
      } catch (...) {
        source.SaveError();
      }
      winrt::check_hresult(target->SetJobPageCount(FinalPageCount, source.Count()));
    });
  }

  HRESULT STDMETHODCALLTYPE MakePage(UINT32 number, float width, float height) noexcept final {
    return Post([number, width, height](NativePrintSource& source) {
      const auto target = source.PreviewTarget();
      const auto page = number == JOB_PAGE_APPLICATION_DEFINED ? 1U : number;
      if (!target || !page || page > source.Count()) return;
      source.DrawPreview(*target, page, {width, height});
    });
  }

  HRESULT STDMETHODCALLTYPE MakeDocument(::IInspectable* options, IPrintDocumentPackageTarget* target) noexcept final {
    if (!target) return E_POINTER;
    winrt::com_ptr<IPrintDocumentPackageTarget> package;
    package.copy_from(target);
    return Post([options = CopyOptions(options), package](NativePrintSource& source) {
      if (source.stopped_) {
        package->Cancel();
        return;
      }
      try {
        source.UpdateLayout(options);
        if (!source.Count()) {
          package->Cancel();
          return;
        }
        source.WriteDocument(*package);
      } catch (...) {
        source.SaveError();
        package->Cancel();
      }
    }, true);
  }

  void Stop() {
    winrt::com_ptr<IPrintPreviewDxgiPackageTarget> target;
    {
      std::scoped_lock lock(preview_mutex_);
      stopped_ = true;
      target = std::move(preview_);
    }
  }

  Outcome Result(printing::PrintTaskCompletion completion) const {
    if (completion == printing::PrintTaskCompletion::Abandoned) {
      return Outcome::Success({SubmissionOutcome::Cancelled, {}});
    }
    if (error_) return Outcome::Failure(*error_);
    if (completion == printing::PrintTaskCompletion::Submitted) {
      return Outcome::Success({SubmissionOutcome::Accepted, {}});
    }
    if (completion == printing::PrintTaskCompletion::Canceled) {
      return Outcome::Success({SubmissionOutcome::Cancelled, {}});
    }
    return Failure<Submission>(PrintErrorCode::PlatformFailure, "Windows could not submit the print document");
  }

private:
  static printing::IPrintTaskOptionsCore CopyOptions(::IInspectable* raw) noexcept {
    if (!raw) return nullptr;
    printing::IPrintTaskOptionsCore options{nullptr};
    raw->QueryInterface(winrt::guid_of<printing::IPrintTaskOptionsCore>(), winrt::put_abi(options));
    return options;
  }

  template <class Function>
  HRESULT Post(Function function, bool after_stop = false) noexcept {
    try {
      scope_.Post([self = get_strong(), function = std::move(function), after_stop] {
        if (self->stopped_ && !after_stop) return;
        try {
          function(*self);
        } catch (...) {
          self->SaveError();
        }
      });
      return S_OK;
    } catch (...) {
      return winrt::to_hresult();
    }
  }

  void SaveError() {
    if (error_) return;
    try {
      throw;
    } catch (const winrt::hresult_error& error) {
      error_ = PrintError{PrintErrorCode::RenderFailed, winrt::to_string(error.message())};
    } catch (const std::exception& error) {
      error_ = PrintError{PrintErrorCode::RenderFailed, error.what()};
    } catch (...) {
      error_ = PrintError{PrintErrorCode::RenderFailed, "The Windows print page could not be rendered"};
    }
  }

  winrt::com_ptr<IPrintPreviewDxgiPackageTarget> PreviewTarget() {
    std::scoped_lock lock(preview_mutex_);
    return preview_;
  }

  void UpdateLayout(const printing::IPrintTaskOptionsCore& options) {
    if (!options) winrt::throw_hresult(E_INVALIDARG);
    const auto page = options.GetPageDescription(1);
    const auto area = page.ImageableRect;
    const Size paper{page.PageSize.Width / dips_per_point, page.PageSize.Height / dips_per_point};
    auto result = ResolveGeometry(paper, {area.X / dips_per_point, area.Y / dips_per_point,
        area.Width / dips_per_point, area.Height / dips_per_point},
        paper.width > paper.height ? Orientation::Landscape : Orientation::Portrait,
        content_.document.options.settings.margins);
    if (!result.Succeeded()) {
      geometry_.reset();
      error_ = std::move(result).Error();
      return;
    }
    const auto geometry = result.Value();
    if (geometry_ && geometry_->paper_size == geometry.paper_size && geometry_->printable_area == geometry.printable_area &&
        geometry_->orientation == geometry.orientation && !error_) {
      return;
    }

    error_.reset();
    geometry_ = geometry;
    painters_.clear();
    drawings_.clear();
    if (const auto* document = std::get_if<PrintableDocument>(&content_.document.source)) {
      auto painters = SelectPainters(*document, geometry, content_.document.options.pages);
      if (!painters.Succeeded()) {
        error_ = std::move(painters).Error();
        return;
      }
      painters_ = std::move(painters).Value();
      drawings_.resize(painters_.size());
    }
  }

  UINT32 Count() const {
    if (!geometry_ || error_) return 0;
    return static_cast<UINT32>(drawings_.empty() ? content_.selected.size() : drawings_.size());
  }

  void DrawPage(ID2D1DeviceContext& context, UINT32 index) {
    const auto& geometry = *geometry_;
    const auto sheet = D2D1::Matrix3x2F::Scale(dips_per_point, dips_per_point);
    context.SetTransform(sheet);
    context.PushAxisAlignedClip(D2DRect(geometry.printable_area), D2D1_ANTIALIAS_MODE_ALIASED);
    try {
      DrawContent(context, index, geometry, sheet);
    } catch (...) {
      context.PopAxisAlignedClip();
      throw;
    }
    context.PopAxisAlignedClip();
  }

  void DrawContent(ID2D1DeviceContext& context, UINT32 index, const PageGeometry& geometry,
                   const D2D1::Matrix3x2F& sheet) {
    if (content_.image) {
      const auto& image = *content_.image;
      const auto dpi = ImageDpi(std::get<FileSnapshot>(content_.document.source));
      const Size size{static_cast<float>(image.width), static_cast<float>(image.height)};
      const auto target = PlacePage({size.width * 72 / dpi.width, size.height * 72 / dpi.height},
          geometry.printable_area, content_.document.options.scaling);
      DrawBitmap(context, size, image.bgra, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), target);
      return;
    }
    if (content_.pdf) {
      const auto page = content_.pdf.GetPage(static_cast<UINT32>(content_.selected[index] - 1));
      const auto size = page.Size();
      if (!(size.Width > 0 && size.Height > 0 && std::isfinite(size.Width) && std::isfinite(size.Height))) {
        error_ = PrintError{PrintErrorCode::InvalidDocument, "A PDF page reports invalid dimensions"};
        winrt::throw_hresult(E_INVALIDARG);
      }
      const auto target = PlacePage({size.Width / dips_per_point, size.Height / dips_per_point},
          geometry.printable_area, content_.document.options.scaling);
      context.SetTransform(D2D1::Matrix3x2F::Translation(target.x, target.y) * sheet);
      auto parameters = PdfRenderParams(sc_PdfRenderParamsDefaultSrcRect,
          static_cast<UINT32>(std::max(1.0F, std::round(target.width))),
          static_cast<UINT32>(std::max(1.0F, std::round(target.height))));
      winrt::check_hresult(content_.pdf_renderer->RenderPageToDeviceContext(
          reinterpret_cast<IUnknown*>(winrt::get_abi(page)), &context, &parameters));
      context.SetTransform(sheet);
      return;
    }

    auto& drawing = drawings_[index];
    if (!drawing) drawing.emplace(RecordPage(painters_[index], geometry));
    auto rendered = ReplayPage(*drawing, geometry.paper_size);
    if (!rendered.Succeeded()) {
      error_ = rendered.Error();
      winrt::throw_hresult(E_FAIL);
    }
    const auto& bitmap = rendered.Value();
    const auto pixels = bitmap.Pixels();
    Bytes premultiplied(pixels.begin(), pixels.end());
    for (std::size_t i = 0; i < premultiplied.size(); i += 4) {
      const auto alpha = std::to_integer<unsigned>(pixels[i + 3]);
      for (std::size_t channel = 0; channel < 3; ++channel) {
        premultiplied[i + channel] = static_cast<std::byte>(
            (std::to_integer<unsigned>(pixels[i + channel]) * alpha + 127) / 255);
      }
    }
    DrawBitmap(context, {static_cast<float>(bitmap.PixelWidth()), static_cast<float>(bitmap.PixelHeight())},
        premultiplied, D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        {0, 0, geometry.paper_size.width, geometry.paper_size.height});
  }

  winrt::com_ptr<ID2D1DeviceContext> CreateContext() {
    winrt::com_ptr<ID2D1DeviceContext> context;
    winrt::check_hresult(content_.graphics->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, context.put()));
    return context;
  }

  void DrawPreview(IPrintPreviewDxgiPackageTarget& target, UINT32 page, Size extent) {
    if (!(extent.width > 0 && extent.height > 0 && std::isfinite(extent.width) && std::isfinite(extent.height))) {
      return;
    }
    const auto paper = geometry_->paper_size;
    const auto dpi = std::min({extent.width / (paper.width * dips_per_point) * display_dpi_,
        extent.height / (paper.height * dips_per_point) * display_dpi_,
        4096.0F * 72 / std::max(paper.width, paper.height)});
    const auto width = static_cast<UINT32>(std::max(1.0F, std::round(paper.width * dpi / 72)));
    const auto height = static_cast<UINT32>(std::max(1.0F, std::round(paper.height * dpi / 72)));
    const auto context = CreateContext();
    context->SetDpi(dpi, dpi);
    winrt::com_ptr<ID2D1Bitmap1> image;
    winrt::check_hresult(context->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0,
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi), image.put()));
    context->SetTarget(image.get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(D2D1::ColorF::White));
    DrawPage(*context, page - 1);
    winrt::check_hresult(context->EndDraw());
    winrt::com_ptr<IDXGISurface> surface;
    winrt::check_hresult(image->GetSurface(surface.put()));
    const auto result = target.DrawPage(page, surface.get(), dpi, dpi);
    // Windows can reject the surface if the preview viewport changed while the page was drawn.
    if (result != E_INVALIDARG) winrt::check_hresult(result);
  }

  void WriteDocument(IPrintDocumentPackageTarget& package) {
    const auto context = CreateContext();
    winrt::com_ptr<ID2D1PrintControl> print;
    winrt::check_hresult(content_.graphics->CreatePrintControl(content_.imaging.get(), &package, nullptr, print.put()));
    const auto paper = geometry_->paper_size;
    const auto size = D2D1::SizeF(paper.width * dips_per_point, paper.height * dips_per_point);
    const auto count = Count();
    for (UINT32 index = 0; index < count; ++index) {
      winrt::com_ptr<ID2D1CommandList> sheet;
      winrt::check_hresult(context->CreateCommandList(sheet.put()));
      context->SetTarget(sheet.get());
      context->BeginDraw();
      DrawPage(*context, index);
      winrt::check_hresult(context->EndDraw());
      context->SetTarget(nullptr);
      winrt::check_hresult(sheet->Close());
      winrt::check_hresult(print->AddPage(sheet.get(), size, nullptr));
    }
    winrt::check_hresult(print->Close());
  }

  NativeContent content_;
  const TaskScope scope_;
  const float display_dpi_;
  std::atomic<bool> stopped_ = false;
  std::mutex preview_mutex_;
  winrt::com_ptr<IPrintPreviewDxgiPackageTarget> preview_;

  // Layout, drawing, and result interpretation run on the application thread.
  std::optional<PageGeometry> geometry_;
  std::vector<PagePainter> painters_;
  std::vector<std::optional<Drawing>> drawings_;
  std::optional<PrintError> error_;
};

std::optional<printing::PrintMediaSize> NativeMedia(std::optional<Size> size) {
  using printing::PrintMediaSize;
  if (!size) return PrintMediaSize::Default;
  constexpr auto points_per_mm = 72.0F / 25.4F;
  constexpr std::pair<Size, PrintMediaSize> media[] = {
      {{210 * points_per_mm, 297 * points_per_mm}, PrintMediaSize::IsoA4},
      {{297 * points_per_mm, 420 * points_per_mm}, PrintMediaSize::IsoA3},
      {{148 * points_per_mm, 210 * points_per_mm}, PrintMediaSize::IsoA5},
      {{182 * points_per_mm, 257 * points_per_mm}, PrintMediaSize::JisB5},
      {{612, 792}, PrintMediaSize::NorthAmericaLetter},
      {{612, 1008}, PrintMediaSize::NorthAmericaLegal},
      {{792, 1224}, PrintMediaSize::NorthAmericaTabloid},
  };
  for (const auto& [paper, code] : media) {
    if (std::abs(paper.width - size->width) <= .5F && std::abs(paper.height - size->height) <= .5F) return code;
  }
  return std::nullopt;
}

void ApplyNativeSettings(const printing::PrintTaskOptions& options, const PrintSettings& settings,
                         printing::PrintMediaSize media) {
  if (media != printing::PrintMediaSize::Default) options.MediaSize(media);
  if (settings.orientation) {
    options.Orientation(*settings.orientation == Orientation::Landscape
        ? printing::PrintOrientation::Landscape : printing::PrintOrientation::Portrait);
  }
  if (settings.copies) options.NumberOfCopies(static_cast<UINT32>(std::min<std::size_t>(*settings.copies, SHRT_MAX)));
  if (settings.duplex) {
    options.Duplex(*settings.duplex == Duplex::LongEdge ? printing::PrintDuplex::TwoSidedLongEdge
        : *settings.duplex == Duplex::ShortEdge ? printing::PrintDuplex::TwoSidedShortEdge : printing::PrintDuplex::OneSided);
  }
  if (settings.color) {
    options.ColorMode(*settings.color == ColorMode::Color ? printing::PrintColorMode::Color
                                                        : printing::PrintColorMode::Grayscale);
  }
  if (const auto extended = options.try_as<printing::IPrintTaskOptions2>()) {
    if (const auto ranges = extended.PageRangeOptions()) {
      ranges.AllowCurrentPage(false);
      ranges.AllowCustomSetOfPages(false);
    }
  }
}

struct NativeDialog {
  printing::PrintManager manager{nullptr};
  winrt::event_token requested{};
  winrt::com_ptr<NativePrintSource> source;
  winrt::Windows::Foundation::IAsyncOperation<bool> ui{nullptr};
  bool registered = false;

  ~NativeDialog() {
    if (source) source->Stop();
    if (registered) manager.PrintTaskRequested(requested);
  }
};

Task<NativeOutcome> TryNativeDialog(WindowHandle owner, const Document& document) {
  const auto media = NativeMedia(document.options.settings.paper_size);
  if (!media) co_return std::nullopt;
  struct RuntimeApartment {
    HRESULT result = RoInitialize(RO_INIT_SINGLETHREADED);
    ~RuntimeApartment() { if (SUCCEEDED(result)) RoUninitialize(); }
  } apartment;
  if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE) co_return std::nullopt;

  auto dialog = std::make_shared<NativeDialog>();
  winrt::com_ptr<IPrintManagerInterop> interop;
  try {
    if (!printing::PrintManager::IsSupported()) co_return std::nullopt;
    interop = winrt::get_activation_factory<printing::PrintManager, IPrintManagerInterop>();
    const auto window = windows::GetPlatformWindow(owner);
    if (!window) co_return Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed");
    winrt::check_hresult(interop->GetForWindow(window, winrt::guid_of<printing::PrintManager>(), winrt::put_abi(dialog->manager)));
  } catch (const winrt::hresult_error&) {
    co_return std::nullopt;
  }

  auto prepared = co_await RunWorker(OpenNativeContent, document);
  if (!prepared.Succeeded()) {
    if (prepared.Error().code == PrintErrorCode::PlatformFailure) co_return std::nullopt;
    co_return Outcome::Failure(std::move(prepared).Error());
  }
  const auto window = windows::GetPlatformWindow(owner);
  if (!window) co_return Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed");
  const auto scope = UseApplicationTaskScope();
  const auto dpi = GetDpiForWindow(window);
  dialog->source = winrt::make_self<NativePrintSource>(std::move(prepared).Value(), scope,
      dpi ? static_cast<float>(dpi) : 96.0F);
  const auto title = winrt::to_hstring(document.options.title);
  const auto started = std::make_shared<std::atomic<bool>>(false);
  co_return co_await AwaitCallback<NativeOutcome>(
      [dialog, interop, scope, title, window, started, settings = document.options.settings, media = *media](
          CallbackCompletion<NativeOutcome> completion) -> std::function<void()> {
    try {
      const auto source = dialog->source;
      dialog->requested = dialog->manager.PrintTaskRequested(
          [source, scope, title, settings, media, completion, started](
              const printing::PrintManager&, const printing::PrintTaskRequestedEventArgs& event) {
        started->store(true);
        try {
          auto task = event.Request().CreatePrintTask(title, [source](const printing::PrintTaskSourceRequestedArgs& args) {
            args.SetSource(source.as<printing::IPrintDocumentSource>());
          });
          task.Completed([scope, source, completion](const printing::PrintTask&,
                                                    const printing::PrintTaskCompletedEventArgs& args) {
            const auto result = args.Completion();
            scope.Post([source, completion, result] { completion.Complete(source->Result(result)); });
          });
          ApplyNativeSettings(task.Options(), settings, media);
        } catch (const winrt::hresult_error& error) {
          completion.Complete(Failure<Submission>(PrintErrorCode::PlatformFailure, winrt::to_string(error.message())));
        }
      });
      dialog->registered = true;
      winrt::check_hresult(interop->ShowPrintUIForWindowAsync(window,
          winrt::guid_of<winrt::Windows::Foundation::IAsyncOperation<bool>>(), winrt::put_abi(dialog->ui)));
      dialog->ui.Completed([completion, started](const winrt::Windows::Foundation::IAsyncOperation<bool>& operation,
                                                  winrt::Windows::Foundation::AsyncStatus status) {
        try {
          if (status == winrt::Windows::Foundation::AsyncStatus::Completed && operation.GetResults()) return;
          if (started->load()) {
            completion.Complete(Failure<Submission>(PrintErrorCode::Unavailable, "Windows did not open the print window"));
          } else {
            completion.Complete(std::nullopt);
          }
        } catch (const winrt::hresult_error& error) {
          completion.Complete(Failure<Submission>(PrintErrorCode::PlatformFailure, winrt::to_string(error.message())));
        }
      });
    } catch (const winrt::hresult_error& error) {
      if (started->load()) {
        completion.Complete(Failure<Submission>(PrintErrorCode::PlatformFailure, winrt::to_string(error.message())));
      } else {
        completion.Complete(std::nullopt);
      }
    }
    return [dialog] {
      dialog->source->Stop();
      try {
        if (dialog->ui) dialog->ui.Cancel();
      } catch (const winrt::hresult_error&) {
      }
    };
  });
}

#endif

Outcome Spool(std::stop_token stop, PrintDevice device, Document document, PageGeometry geometry) {
  const Apartment apartment;
  if (FAILED(apartment.result)) return Failure<Submission>(PrintErrorCode::PlatformFailure, "Could not initialize Windows imaging");
  IWICImagingFactory* raw = nullptr;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&raw)))) {
    return Failure<Submission>(PrintErrorCode::PlatformFailure, "Windows Imaging Component is unavailable");
  }
  const Com<IWICImagingFactory> factory(raw);

  std::optional<Raster> image;
  const auto* file = std::get_if<FileSnapshot>(&document.source);
  const auto* rendered = std::get_if<RasterPages>(&document.source);
  std::size_t count = rendered ? rendered->page_ends.size() : 1;
#if defined(HUXERUI_PRINT_WINRT_PDF)
  PdfDocument pdf{nullptr};
#endif
  if (file && file->format == FileFormat::Pdf) {
#if defined(HUXERUI_PRINT_WINRT_PDF)
    try {
      pdf = OpenPdf(*file->bytes);
      count = pdf.PageCount();
    } catch (const winrt::hresult_error& error) {
      return Failure<Submission>(PrintErrorCode::InvalidDocument, winrt::to_string(error.message()));
    }
#else
    return Failure<Submission>(PrintErrorCode::UnsupportedFormat, "The Windows SDK PDF projection is unavailable");
#endif
  } else if (file) {
    auto decoded = Decode(factory.get(), *file->bytes);
    if (!decoded.Succeeded()) return Outcome::Failure(std::move(decoded).Error());
    image.emplace(std::move(decoded).Value());
  }
  const auto pages = SelectPages(count, document.options.pages);
  if (!pages.Succeeded()) return Outcome::Failure(pages.Error());
  if (stop.stop_requested()) return Failure<Submission>(PrintErrorCode::Cancelled, "Print submission stopped");
  const auto title = Wide(document.options.title);
  DOCINFOW info{};
  info.cbSize = sizeof(info);
  info.lpszDocName = title.empty() ? L"Print document" : title.c_str();
  const auto dc = device.dc.get();
  const int id = StartDocW(dc, &info);
  if (id <= 0) {
    if (GetLastError() == ERROR_CANCELLED) return Outcome::Success({SubmissionOutcome::Cancelled, {}});
    return Failure<Submission>(PrintErrorCode::PlatformFailure, WithError("The system rejected the print job"));
  }
  struct AbortJob {
    HDC dc;
    ~AbortJob() { if (dc) AbortDoc(dc); }
  } cleanup{dc};
  for (const auto number : pages.Value()) {
    if (stop.stop_requested()) return Failure<Submission>(PrintErrorCode::Cancelled, "Print submission stopped");
    if (StartPage(dc) <= 0) return Failure<Submission>(PrintErrorCode::PlatformFailure, WithError("Could not start a print page"));
    SetGraphicsMode(dc, GM_ADVANCED);
    const XFORM points{GetDeviceCaps(dc, LOGPIXELSX) / 72.0F, 0, 0, GetDeviceCaps(dc, LOGPIXELSY) / 72.0F,
        -static_cast<float>(GetDeviceCaps(dc, PHYSICALOFFSETX)), -static_cast<float>(GetDeviceCaps(dc, PHYSICALOFFSETY))};
    const auto clip = WinRect(geometry.printable_area);
    if (!SetWorldTransform(dc, &points) || IntersectClipRect(dc, clip.left, clip.top, clip.right, clip.bottom) == ERROR) {
      return Failure<Submission>(PrintErrorCode::RenderFailed, WithError("Could not apply print page coordinates"));
    }
    bool drawn = false;
    if (rendered) {
      auto raster = Decode(factory.get(), rendered->Page(number - 1));
      if (!raster.Succeeded()) return Failure<Submission>(PrintErrorCode::RenderFailed, raster.Error().message);
      drawn = DrawRaster(dc, raster.Value(), rendered->target);
    } else if (image) {
      const auto dpi = ImageDpi(*file);
      const auto target = PlacePage({image->width * 72.0F / dpi.width, image->height * 72.0F / dpi.height},
                                    geometry.printable_area, document.options.scaling);
      drawn = DrawRaster(dc, *image, target);
    }
#if defined(HUXERUI_PRINT_WINRT_PDF)
    else {
      try {
        const auto page = pdf.GetPage(static_cast<unsigned>(number - 1));
        const auto size = page.Size();
        if (size.Width <= 0 || size.Height <= 0) {
          return Failure<Submission>(PrintErrorCode::InvalidDocument, "A PDF page reports invalid dimensions");
        }
        const auto target = PlacePage({size.Width * .75F, size.Height * .75F}, geometry.printable_area, document.options.scaling);
        auto raster = RasterizePdf(factory.get(), page, target);
        if (!raster.Succeeded()) return Outcome::Failure(std::move(raster).Error());
        drawn = DrawRaster(dc, raster.Value(), target);
      } catch (const winrt::hresult_error& error) {
        return Failure<Submission>(PrintErrorCode::RenderFailed, winrt::to_string(error.message()));
      }
    }
#else
    (void)number;
#endif
    if (!drawn) return Failure<Submission>(PrintErrorCode::RenderFailed, "A print page could not be drawn");
    SelectClipRgn(dc, nullptr);
    if (EndPage(dc) <= 0) return Failure<Submission>(PrintErrorCode::PlatformFailure, WithError("Could not finish a print page"));
  }
  if (EndDoc(dc) <= 0) return Failure<Submission>(PrintErrorCode::PlatformFailure, WithError("The print job failed"));
  cleanup.dc = nullptr;
  return Outcome::Success({SubmissionOutcome::Accepted,
      Access::MakeJob([name = device.name, id] { return RunWorker(QueryJob, name, static_cast<DWORD>(id)); },
                      [name = device.name, id] { return RunWorker(CancelJob, name, static_cast<DWORD>(id)); })});
}

Task<Outcome> Print(PrintDevice device, Document document) {
  const auto geometry = Geometry(device, document.options.settings.margins);
  if (!geometry.Succeeded()) co_return Outcome::Failure(geometry.Error());
  auto prepared = co_await PrepareRasterPages(document, geometry.Value());
  if (!prepared.Succeeded()) co_return Outcome::Failure(std::move(prepared).Error());
  WorkerSequence worker;
  co_return co_await worker.Run(Spool, std::move(device), std::move(document), geometry.Value());
}

class WindowsBackend final : public Backend {
public:
  PrintCapabilities Capabilities() const override {
    return {.can_show_dialog = true, .can_enumerate_printers = true, .can_submit_directly = true};
  }

  Task<PrintResult<std::vector<Printer>>> EnumerateAsync() override {
    const auto queues = co_await RunWorker(Enumerate);
    if (!queues.Succeeded()) co_return PrintResult<std::vector<Printer>>::Failure(queues.Error());
    std::vector<Printer> result;
    for (const auto& queue : queues.Value()) {
      auto name = Utf8(queue);
      result.push_back(MakePrinter(name, name));
    }
    co_return PrintResult<std::vector<Printer>>::Success(std::move(result));
  }

  Task<PrintResult<PrinterCapabilities>> QueryAsync(std::string id) override {
    co_return co_await RunWorker(Query, Wide(id));
  }

  Task<Outcome> ShowAsync(WindowHandle owner, Document document) override {
#if defined(HUXERUI_PRINT_WINRT_DIALOG)
    auto native = co_await TryNativeDialog(owner, document);
    if (native) co_return std::move(*native);
#endif
    auto defaults = co_await RunWorker(DefaultDestination);
    const auto parent = windows::GetPlatformWindow(owner);
    if (!parent) co_return Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed");
    auto device = Dialog(parent, document.options.settings, std::move(defaults));
    if (!device.Succeeded()) co_return Outcome::Failure(std::move(device).Error());
    if (!device->dc) co_return Outcome::Success({SubmissionOutcome::Cancelled, {}});
    co_return co_await Print(std::move(device).Value(), std::move(document));
  }

  Task<Outcome> SubmitAsync(std::string id, Document document) override {
    auto device = co_await RunWorker(DeviceFor, Wide(id), document.options.settings);
    if (!device.Succeeded()) co_return Outcome::Failure(std::move(device).Error());
    co_return co_await Print(std::move(device).Value(), std::move(document));
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<WindowsBackend>();
}

} // namespace huxerui::print::detail
