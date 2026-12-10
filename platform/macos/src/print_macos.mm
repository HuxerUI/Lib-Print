#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <PDFKit/PDFKit.h>

#include "../../../src/print_internal.h"
#include "../../cups/src/print_queue.h"

#include <cmath>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

#include <huxerui/macos/platform_registry.h>

@interface HUXPrintPanelDelegate : NSObject
- (instancetype)initWithCompletion:(void (^)(BOOL))completion;
- (void)panelDidEnd:(NSPrintPanel*)panel returnCode:(NSInteger)response contextInfo:(void*)context;
- (void)operationDidRun:(NSPrintOperation*)operation success:(BOOL)success contextInfo:(void*)context;
@end

@implementation HUXPrintPanelDelegate {
  void (^completion_)(BOOL);
}

- (instancetype)initWithCompletion:(void (^)(BOOL))completion {
  self = [super init];
  if (self) {
    completion_ = [completion copy];
  }
  return self;
}

- (void)panelDidEnd:(NSPrintPanel*)panel returnCode:(NSInteger)response contextInfo:(void*)context {
  (void)panel;
  (void)context;
  [self complete:response == NSModalResponseOK];
}

- (void)operationDidRun:(NSPrintOperation*)operation success:(BOOL)success contextInfo:(void*)context {
  (void)operation;
  (void)context;
  [self complete:success];
}

- (void)complete:(BOOL)accepted {
  auto completion = completion_;
  completion_ = nil;
  if (completion) {
    completion(accepted);
  }
}

@end

namespace huxerui::print::detail {
namespace {

struct ReleaseCF {
  void operator()(CFTypeRef value) const noexcept { CFRelease(value); }
};

template <class T> using CF = std::unique_ptr<std::remove_pointer_t<T>, ReleaseCF>;

CGRect QuartzRect(Rect rect) {
  return CGRectMake(rect.x, rect.y, rect.width, rect.height);
}

CF<CFDataRef> Data(std::span<const std::byte> bytes) {
  return CF<CFDataRef>(CFDataCreateWithBytesNoCopy(kCFAllocatorDefault,
      reinterpret_cast<const UInt8*>(bytes.data()), bytes.size(), kCFAllocatorNull));
}

CF<CGImageSourceRef> OpenImage(std::span<const std::byte> bytes) {
  return CF<CGImageSourceRef>(CGImageSourceCreateWithData(Data(bytes).get(), nullptr));
}

void DrawImage(CGContextRef context, CGImageRef image, Rect destination) {
  CGContextSaveGState(context);
  CGContextTranslateCTM(context, destination.x, destination.y + destination.height);
  CGContextScaleCTM(context, 1, -1);
  CGContextDrawImage(context, CGRectMake(0, 0, destination.width, destination.height), image);
  CGContextRestoreGState(context);
}

void DrawImagePage(CGContextRef context, CGImageRef image, const PageGeometry& geometry, Rect target) {
  CGPDFContextBeginPage(context, nullptr);
  CGContextTranslateCTM(context, 0, geometry.paper_size.height);
  CGContextScaleCTM(context, 1, -1);
  CGContextClipToRect(context, QuartzRect(geometry.printable_area));
  DrawImage(context, image, target);
  CGPDFContextEndPage(context);
}

Size ImageSize(CGImageSourceRef source, CGImageRef image) {
  const CF<CFDictionaryRef> properties(CGImageSourceCopyPropertiesAtIndex(source, 0, nullptr));
  const auto dpi = [&](CFStringRef key) {
    if (properties) {
      double value = 0;
      const auto number = static_cast<CFNumberRef>(CFDictionaryGetValue(properties.get(), key));
      if (number && CFGetTypeID(number) == CFNumberGetTypeID() &&
          CFNumberGetValue(number, kCFNumberDoubleType, &value) && value > 0 && std::isfinite(value)) {
        return value;
      }
    }
    return 96.0;
  };
  return {static_cast<float>(CGImageGetWidth(image) * 72.0 / dpi(kCGImagePropertyDPIWidth)),
          static_cast<float>(CGImageGetHeight(image) * 72.0 / dpi(kCGImagePropertyDPIHeight))};
}

class PdfOutput {
public:
  explicit PdfOutput(Size paper_size)
      : data_(CFDataCreateMutable(kCFAllocatorDefault, 0)),
        consumer_(CGDataConsumerCreateWithCFData(data_.get())),
        context_(nullptr) {
    const CGRect media = CGRectMake(0, 0, paper_size.width, paper_size.height);
    if (consumer_) {
      context_.reset(CGPDFContextCreate(consumer_.get(), &media, nullptr));
    }
  }

  CGContextRef Context() const { return context_.get(); }

  PrintResult<Bytes> Finish() {
    CGPDFContextClose(context_.get());
    const auto* bytes = reinterpret_cast<const std::byte*>(CFDataGetBytePtr(data_.get()));
    const auto length = CFDataGetLength(data_.get());
    if (!bytes || length <= 0) {
      return Failure<Bytes>(PrintErrorCode::RenderFailed, "Could not encode the print PDF");
    }
    return PrintResult<Bytes>::Success(Bytes(bytes, bytes + length));
  }

private:
  CF<CFMutableDataRef> data_;
  CF<CGDataConsumerRef> consumer_;
  CF<CGContextRef> context_;
};

PrintResult<Bytes> RenderPdf(std::stop_token stop, Document document, PageGeometry geometry) {
  @autoreleasepool {
    PdfOutput output(geometry.paper_size);
    const auto context = output.Context();
    if (!context) {
      return Failure<Bytes>(PrintErrorCode::RenderFailed, "Could not create a PDF drawing context");
    }
    if (const auto* pages = std::get_if<RasterPages>(&document.source)) {
      for (std::size_t index = 0; index < pages->page_ends.size(); ++index) {
        if (stop.stop_requested()) {
          return Failure<Bytes>(PrintErrorCode::Cancelled, "PDF encoding stopped");
        }
        const auto source = OpenImage(pages->Page(index));
        const CF<CGImageRef> image(source ? CGImageSourceCreateImageAtIndex(source.get(), 0, nullptr) : nullptr);
        if (!image) {
          return Failure<Bytes>(PrintErrorCode::RenderFailed, "Could not open a rendered print page");
        }
        DrawImagePage(context, image.get(), geometry, pages->target);
      }
      return output.Finish();
    }
    const auto& file = std::get<FileSnapshot>(document.source);
    if (file.format == FileFormat::Pdf) {
      const auto data = Data(*file.bytes);
      const CF<CGDataProviderRef> provider(CGDataProviderCreateWithCFData(data.get()));
      const CF<CGPDFDocumentRef> pdf(CGPDFDocumentCreateWithProvider(provider.get()));
      if (!pdf || !CGPDFDocumentIsUnlocked(pdf.get()) || !CGPDFDocumentAllowsPrinting(pdf.get())) {
        return Failure<Bytes>(PrintErrorCode::InvalidDocument, "The PDF is unreadable, locked, or disallows printing");
      }
      const auto pages = SelectPages(CGPDFDocumentGetNumberOfPages(pdf.get()), document.options.pages);
      if (!pages.Succeeded()) {
        return PrintResult<Bytes>::Failure(pages.Error());
      }
      for (const auto index : pages.Value()) {
        if (stop.stop_requested()) {
          return Failure<Bytes>(PrintErrorCode::Cancelled, "PDF encoding stopped");
        }
        const auto page = CGPDFDocumentGetPage(pdf.get(), index);
        if (!page) {
          return Failure<Bytes>(PrintErrorCode::InvalidDocument, "A selected PDF page could not be opened");
        }
        const auto crop = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
        Size size{static_cast<float>(crop.size.width), static_cast<float>(crop.size.height)};
        if (CGPDFPageGetRotationAngle(page) % 180 != 0) {
          std::swap(size.width, size.height);
        }
        if (size.width <= 0 || size.height <= 0 || !std::isfinite(size.width) || !std::isfinite(size.height)) {
          return Failure<Bytes>(PrintErrorCode::InvalidDocument, "The PDF page has invalid dimensions");
        }
        const auto area = geometry.printable_area;
        auto target = PlacePage(size, area, document.options.scaling);
        target.y = geometry.paper_size.height - target.y - target.height;
        CGPDFContextBeginPage(context, nullptr);
        CGContextClipToRect(context, CGRectMake(area.x, geometry.paper_size.height - area.y - area.height,
                                               area.width, area.height));
        CGContextConcatCTM(context, CGPDFPageGetDrawingTransform(page, kCGPDFCropBox, QuartzRect(target), 0, true));
        CGContextDrawPDFPage(context, page);
        CGPDFContextEndPage(context);
      }
    } else {
      const auto pages = SelectPages(1, document.options.pages);
      if (!pages.Succeeded()) {
        return PrintResult<Bytes>::Failure(pages.Error());
      }
      const auto source = OpenImage(*file.bytes);
      const CF<CGImageRef> image(source ? CGImageSourceCreateImageAtIndex(source.get(), 0, nullptr) : nullptr);
      if (!image) {
        return Failure<Bytes>(PrintErrorCode::InvalidDocument, "The source image could not be decoded");
      }
      const auto size = ImageSize(source.get(), image.get());
      const auto target = PlacePage(size, geometry.printable_area, document.options.scaling);
      DrawImagePage(context, image.get(), geometry, target);
    }
    return output.Finish();
  }
}

Task<PrintResult<Bytes>> BuildPdfAsync(Document& document, PageGeometry geometry) {
  auto prepared = co_await PrepareRasterPages(document, geometry);
  if (!prepared.Succeeded()) {
    co_return PrintResult<Bytes>::Failure(std::move(prepared).Error());
  }
  WorkerSequence worker;
  co_return co_await worker.Run(RenderPdf, document, geometry);
}

NSString* String(std::string_view value) {
  return [[NSString alloc] initWithBytes:value.data() length:value.size() encoding:NSUTF8StringEncoding];
}

void ApplySettings(NSPrintInfo* info, const PrintSettings& settings) {
  if (settings.paper_size) {
    const auto size = *settings.paper_size;
    info.paperSize = NSMakeSize(size.width, size.height);
  }
  if (settings.orientation) {
    info.orientation = *settings.orientation == Orientation::Landscape
        ? NSPaperOrientationLandscape : NSPaperOrientationPortrait;
  }
  if (settings.copies) {
    info.dictionary[NSPrintCopies] = @(*settings.copies);
  }
  if (settings.duplex || settings.color) {
    auto system_settings = static_cast<PMPrintSettings>(info.PMPrintSettings);
    if (settings.duplex) {
      const auto mode = *settings.duplex == Duplex::LongEdge ? kPMDuplexNoTumble
          : *settings.duplex == Duplex::ShortEdge ? kPMDuplexTumble : kPMDuplexNone;
      (void)PMSetDuplex(system_settings, mode);
    }
    if (settings.color) {
      (void)PMPrintSettingsSetValue(system_settings, CFSTR("print-color-mode"),
          *settings.color == ColorMode::Color ? CFSTR("color") : CFSTR("monochrome"), false);
    }
    [info updateFromPMPrintSettings];
  }
}

PrintResult<PageGeometry> Geometry(NSPrintInfo* info, const std::optional<Margins>& margins) {
  const auto size = info.paperSize;
  const auto rect = info.imageablePageBounds;
  return ResolveGeometry({static_cast<float>(size.width), static_cast<float>(size.height)},
      {static_cast<float>(rect.origin.x), static_cast<float>(size.height - NSMaxY(rect)),
       static_cast<float>(rect.size.width), static_cast<float>(rect.size.height)},
      info.orientation == NSPaperOrientationLandscape ? Orientation::Landscape : Orientation::Portrait,
      margins);
}

Task<PrintResult<bool>> ShowPanel(WindowHandle owner, NSPrintInfo* info) {
  co_return co_await AwaitCallback<PrintResult<bool>>(
      [owner = std::move(owner), info](CallbackCompletion<PrintResult<bool>> completion) -> std::function<void()> {
    NSWindow* window = macos::GetPlatformWindow(owner);
    if (!window) {
      completion.Complete(Failure<bool>(PrintErrorCode::Unavailable, "The platform print window is unavailable"));
      return {};
    }
    if (window.attachedSheet) {
      completion.Complete(Failure<bool>(PrintErrorCode::Busy, "The print window already has a sheet"));
      return {};
    }

    NSPrintPanel* panel = [NSPrintPanel printPanel];
    panel.options = NSPrintPanelShowsCopies | NSPrintPanelShowsPaperSize |
                    NSPrintPanelShowsOrientation | NSPrintPanelShowsScaling;
    __block HUXPrintPanelDelegate* delegate = nil;
    auto finished = ^(BOOL accepted) {
      completion.Complete(PrintResult<bool>::Success(static_cast<bool>(accepted)));
      delegate = nil;
    };
    if (@available(macOS 14.0, *)) {
      [panel beginSheetUsingPrintInfo:info onWindow:window completionHandler:^(NSPrintPanelResult result) {
        finished(result == NSPrintPanelResultPrinted);
      }];
    } else {
      delegate = [[HUXPrintPanelDelegate alloc] initWithCompletion:finished];
      [panel beginSheetWithPrintInfo:info modalForWindow:window delegate:delegate
                      didEndSelector:@selector(panelDidEnd:returnCode:contextInfo:) contextInfo:nullptr];
    }

    __weak NSWindow* parent = window;
    __weak NSWindow* sheet = window.attachedSheet;
    return [parent, sheet] {
      NSWindow* retained_parent = parent;
      NSWindow* retained_sheet = sheet;
      if (retained_sheet && retained_parent.attachedSheet == retained_sheet) {
        [retained_parent endSheet:retained_sheet returnCode:NSModalResponseCancel];
      }
    };
  });
}

Task<PrintResult<Submission>> PrintPdf(WindowHandle owner, NSPrintInfo* info, const std::string& title, Bytes pdf) {
  co_return co_await AwaitCallback<PrintResult<Submission>>(
      [owner = std::move(owner), info, title, pdf = std::move(pdf)](
          CallbackCompletion<PrintResult<Submission>> completion) -> std::function<void()> {
    NSWindow* window = macos::GetPlatformWindow(owner);
    if (!window) {
      completion.Complete(Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed"));
      return {};
    }
    PDFDocument* printable = [[PDFDocument alloc] initWithData:[NSData dataWithBytes:pdf.data() length:pdf.size()]];
    NSPrintOperation* operation = [printable printOperationForPrintInfo:info scalingMode:kPDFPrintPageScaleNone
                                                             autoRotate:NO];
    if (!operation) {
      completion.Complete(Failure<Submission>(PrintErrorCode::RenderFailed, "Could not open the prepared print PDF"));
      return {};
    }
    operation.jobTitle = String(title) ?: @"Print document";
    operation.showsPrintPanel = NO;
    operation.showsProgressPanel = YES;
    operation.canSpawnSeparateThread = YES;
    __block HUXPrintPanelDelegate* delegate = nil;
    delegate = [[HUXPrintPanelDelegate alloc] initWithCompletion:^(BOOL accepted) {
      if (accepted) {
        completion.Complete(PrintResult<Submission>::Success({SubmissionOutcome::Accepted, {}}));
      } else {
        completion.Complete(Failure<Submission>(PrintErrorCode::PlatformFailure, "The system print operation failed"));
      }
      delegate = nil;
    }];
    [operation runOperationModalForWindow:window delegate:delegate
                           didRunSelector:@selector(operationDidRun:success:contextInfo:) contextInfo:nullptr];
    return {};
  });
}

class MacBackend final : public Backend {
public:
  PrintCapabilities Capabilities() const override {
    return {.can_show_dialog = true, .can_enumerate_printers = true, .can_submit_directly = true};
  }

  Task<PrintResult<std::vector<Printer>>> EnumerateAsync() override {
    const auto queues = co_await RunWorker(EnumerateQueues);
    if (!queues.Succeeded()) {
      co_return PrintResult<std::vector<Printer>>::Failure(queues.Error());
    }
    std::vector<Printer> printers;
    for (const auto& queue : queues.Value()) {
      printers.push_back(MakePrinter(queue.id, queue.name));
    }
    co_return PrintResult<std::vector<Printer>>::Success(std::move(printers));
  }

  Task<PrintResult<PrinterCapabilities>> QueryAsync(std::string id) override {
    co_return co_await RunWorker(QueryQueue, std::move(id));
  }

  Task<PrintResult<Submission>> ShowAsync(WindowHandle owner, Document document) override {
    NSPrintInfo* info = NSPrintInfo.sharedPrintInfo.copy;
    ApplySettings(info, document.options.settings);
    const auto setup = co_await ShowPanel(owner, info);
    if (!setup.Succeeded()) {
      co_return PrintResult<Submission>::Failure(setup.Error());
    }
    if (!setup.Value() || [info.jobDisposition isEqualToString:NSPrintCancelJob]) {
      co_return PrintResult<Submission>::Success({SubmissionOutcome::Cancelled, {}});
    }
    const auto geometry = Geometry(info, document.options.settings.margins);
    if (!geometry.Succeeded()) {
      co_return PrintResult<Submission>::Failure(geometry.Error());
    }
    auto pdf = co_await BuildPdfAsync(document, geometry.Value());
    if (!pdf.Succeeded()) {
      co_return PrintResult<Submission>::Failure(std::move(pdf).Error());
    }
    info.dictionary[NSPrintAllPages] = @YES;
    [info.dictionary removeObjectForKey:NSPrintFirstPage];
    [info.dictionary removeObjectForKey:NSPrintLastPage];
    co_return co_await PrintPdf(std::move(owner), info, document.options.title, std::move(pdf).Value());
  }

  Task<PrintResult<Submission>> SubmitAsync(std::string id, Document document) override {
    auto setup = co_await RunWorker(ConfigureQueue, id, document.options.settings);
    if (!setup.Succeeded()) {
      co_return PrintResult<Submission>::Failure(std::move(setup).Error());
    }
    auto pdf = co_await BuildPdfAsync(document, setup.Value().geometry);
    if (!pdf.Succeeded()) {
      co_return PrintResult<Submission>::Failure(std::move(pdf).Error());
    }
    WorkerSequence worker;
    co_return co_await worker.Run(SendToQueue, std::move(id), document.options.title,
                                  std::move(setup).Value(), std::move(pdf).Value());
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<MacBackend>();
}

} // namespace huxerui::print::detail
