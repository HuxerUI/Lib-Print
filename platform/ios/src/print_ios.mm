#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UIKit/UIKit.h>

#include "../../../src/print_internal.h"

#include <atomic>
#include <cmath>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

#include <huxerui/ios/platform_registry.h>

@interface HUXPrintPresenter : NSObject <UIPrintInteractionControllerDelegate, UIPrinterPickerControllerDelegate>
@property(nonatomic, weak) UIViewController* owner;
@property(nonatomic) CGSize requestedPaper;
@end

@implementation HUXPrintPresenter

- (UIViewController*)printInteractionControllerParentViewController:(UIPrintInteractionController*)controller {
  (void)controller;
  return self.owner;
}

- (UIViewController*)printerPickerControllerParentViewController:(UIPrinterPickerController*)controller {
  (void)controller;
  return self.owner;
}

- (UIPrintPaper*)printInteractionController:(UIPrintInteractionController*)controller
                                choosePaper:(NSArray<UIPrintPaper*>*)papers {
  (void)controller;
  return [UIPrintPaper bestPaperForPageSize:self.requestedPaper withPapersFromArray:papers];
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

struct PickedPrinter {
  std::string id;
  std::string name;
};

NSString* String(std::string_view value) {
  return [[NSString alloc] initWithBytes:value.data() length:value.size() encoding:NSUTF8StringEncoding];
}

std::string Diagnostic(NSError* error, const char* fallback) {
  const char* message = error.localizedDescription.UTF8String;
  return message && *message ? message : fallback;
}

UIViewController* Origin(const WindowHandle& owner) {
  UIWindow* window = ios::GetPlatformWindow(owner);
  return window && window.windowScene.activationState == UISceneActivationStateForegroundActive
      ? window.rootViewController : nil;
}

UIPrinter* ResolvePrinter(const std::string& id) {
  NSURL* url = [NSURL URLWithString:String(id)];
  return url ? [UIPrinter printerWithURL:url] : nil;
}

Task<PrintResult<PrinterCapabilities>> Contact(UIPrinter* printer) {
  co_return co_await AwaitCallback<PrintResult<PrinterCapabilities>>(
      [printer](CallbackCompletion<PrintResult<PrinterCapabilities>> completion) -> std::function<void()> {
    if (!printer) {
      completion.Complete(Failure<PrinterCapabilities>(PrintErrorCode::Unavailable, "The selected printer is unavailable"));
      return {};
    }
    [printer contactPrinter:^(BOOL available) {
      if (!available) {
        completion.Complete(Failure<PrinterCapabilities>(PrintErrorCode::Unavailable, "The selected printer did not respond"));
        return;
      }
      PrinterCapabilities result;
      result.color_modes = printer.supportsColor
          ? std::vector<ColorMode>{ColorMode::Grayscale, ColorMode::Color} : std::vector<ColorMode>{ColorMode::Grayscale};
      result.duplex_modes = printer.supportsDuplex
          ? std::vector<Duplex>{Duplex::Simplex, Duplex::LongEdge, Duplex::ShortEdge} : std::vector<Duplex>{Duplex::Simplex};
      completion.Complete(PrintResult<PrinterCapabilities>::Success(std::move(result)));
    }];
    return {};
  });
}

Task<PrintResult<std::optional<PickedPrinter>>> ShowPicker(WindowHandle owner) {
  using Result = PrintResult<std::optional<PickedPrinter>>;
  co_return co_await AwaitCallback<Result>(
      [owner = std::move(owner)](CallbackCompletion<Result> completion) -> std::function<void()> {
    UIViewController* origin = Origin(owner);
    if (!origin || origin.presentedViewController) {
      completion.Complete(Failure<std::optional<PickedPrinter>>(
          origin ? PrintErrorCode::Busy : PrintErrorCode::Unavailable, "The originating window cannot present the printer picker"));
      return {};
    }
    UIPrinterPickerController* picker = [UIPrinterPickerController printerPickerControllerWithInitiallySelectedPrinter:nil];
    HUXPrintPresenter* presenter = [HUXPrintPresenter new];
    presenter.owner = origin;
    picker.delegate = presenter;
    const BOOL shown = [picker presentFromRect:origin.view.bounds inView:origin.view animated:YES
                          completionHandler:^(UIPrinterPickerController* result, BOOL selected, NSError* error) {
      (void)presenter;
      if (error) {
        completion.Complete(Failure<std::optional<PickedPrinter>>(PrintErrorCode::PlatformFailure,
            Diagnostic(error, "The printer picker failed")));
      } else if (selected && result.selectedPrinter.URL.absoluteString.UTF8String) {
        const auto name = result.selectedPrinter.displayName.UTF8String;
        completion.Complete(Result::Success(PickedPrinter{result.selectedPrinter.URL.absoluteString.UTF8String,
                                                          name ? name : ""}));
      } else {
        completion.Complete(Result::Success(std::nullopt));
      }
    }];
    if (!shown) {
      completion.Complete(Failure<std::optional<PickedPrinter>>(PrintErrorCode::Unavailable, "The system printer picker did not open"));
      return {};
    }
    return [picker] { [picker dismissAnimated:YES]; };
  });
}

Task<PrintResult<Submission>> Present(std::shared_ptr<std::atomic_bool> active, std::optional<WindowHandle> owner,
                                     UIPrinter* printer, PrintOptions options, PageGeometry geometry, Bytes bytes) {
  co_return co_await AwaitCallback<PrintResult<Submission>>(
      [active, owner = std::move(owner), printer, options = std::move(options), geometry, bytes = std::move(bytes)](
          CallbackCompletion<PrintResult<Submission>> completion) -> std::function<void()> {
    UIViewController* origin = owner ? Origin(*owner) : nil;
    if (owner && (!origin || origin.presentedViewController)) {
      completion.Complete(Failure<Submission>(origin ? PrintErrorCode::Busy : PrintErrorCode::Unavailable,
          "The originating window cannot present system printing"));
      return {};
    }
    if (active->exchange(true)) {
      completion.Complete(Failure<Submission>(PrintErrorCode::Busy, "System printing is already active"));
      return {};
    }
    const auto lease = std::shared_ptr<void>(nullptr, [active](void*) { active->store(false); });
    UIPrintInteractionController* controller = UIPrintInteractionController.sharedPrintController;
    HUXPrintPresenter* presenter = [HUXPrintPresenter new];
    presenter.owner = origin;
    presenter.requestedPaper = CGSizeMake(geometry.paper_size.width, geometry.paper_size.height);
    controller.delegate = presenter;
    UIPrintInfo* info = UIPrintInfo.printInfo;
    info.jobName = String(options.title) ?: @"Print document";
    info.orientation = geometry.orientation == Orientation::Landscape
        ? UIPrintInfoOrientationLandscape : UIPrintInfoOrientationPortrait;
    if (options.settings.duplex) {
      info.duplex = *options.settings.duplex == Duplex::LongEdge ? UIPrintInfoDuplexLongEdge
          : *options.settings.duplex == Duplex::ShortEdge ? UIPrintInfoDuplexShortEdge : UIPrintInfoDuplexNone;
    }
    if (options.settings.color == ColorMode::Grayscale) {
      info.outputType = UIPrintInfoOutputGrayscale;
    }
    controller.printInfo = info;
    controller.showsPaperSelectionForLoadedPapers = YES;
    controller.showsNumberOfCopies = YES;
    controller.printingItem = [NSData dataWithBytes:bytes.data() length:bytes.size()];

    auto finished = ^(UIPrintInteractionController* current, BOOL completed, NSError* error) {
      (void)lease;
      (void)presenter;
      current.printingItem = nil;
      current.delegate = nil;
      if (error) {
        completion.Complete(Failure<Submission>(PrintErrorCode::PlatformFailure,
            Diagnostic(error, "The system print operation failed")));
      } else {
        completion.Complete(PrintResult<Submission>::Success(
            {completed ? SubmissionOutcome::Accepted : SubmissionOutcome::Cancelled, {}}));
      }
    };

    const BOOL started = printer ? [controller printToPrinter:printer completionHandler:finished]
        : [controller presentFromRect:origin.view.bounds inView:origin.view animated:YES completionHandler:finished];
    if (!started) {
      controller.printingItem = nil;
      controller.delegate = nil;
      completion.Complete(Failure<Submission>(PrintErrorCode::Unavailable, "The system print operation did not start"));
      return {};
    }
    if (printer) {
      return {};
    }
    return [controller] { [controller dismissAnimated:YES]; };
  });
}

class IosBackend final : public Backend {
public:
  PrintCapabilities Capabilities() const override {
    const bool available = UIPrintInteractionController.isPrintingAvailable;
    return {.can_show_dialog = available, .can_pick_printer = available, .can_submit_directly = available};
  }

  Task<PrintResult<std::optional<Printer>>> PickAsync(WindowHandle owner) override {
    if (!Capabilities().can_pick_printer) {
      co_return Failure<std::optional<Printer>>(PrintErrorCode::Unsupported, "The system printer picker is unavailable");
    }
    const auto result = co_await ShowPicker(std::move(owner));
    if (!result.Succeeded()) {
      co_return PrintResult<std::optional<Printer>>::Failure(result.Error());
    }
    if (!result.Value()) {
      co_return PrintResult<std::optional<Printer>>::Success(std::nullopt);
    }
    co_return PrintResult<std::optional<Printer>>::Success(MakePrinter(result.Value()->id, result.Value()->name));
  }

  Task<PrintResult<PrinterCapabilities>> QueryAsync(std::string id) override {
    co_return co_await Contact(ResolvePrinter(id));
  }

  Task<PrintResult<Submission>> ShowAsync(WindowHandle owner, Document document) override {
    co_return co_await Print(std::move(owner), nil, std::move(document));
  }

  Task<PrintResult<Submission>> SubmitAsync(std::string id, Document document) override {
    const auto& settings = document.options.settings;
    if (settings.paper_size || settings.orientation || settings.duplex || (settings.copies && *settings.copies != 1)) {
      co_return Failure<Submission>(PrintErrorCode::Unsupported,
          "UIKit direct printing cannot guarantee the requested paper, orientation, sides or copy count");
    }
    UIPrinter* printer = ResolvePrinter(id);
    const auto capabilities = co_await Contact(printer);
    if (!capabilities.Succeeded()) {
      co_return PrintResult<Submission>::Failure(capabilities.Error());
    }
    if (settings.color == ColorMode::Color && !printer.supportsColor) {
      co_return Failure<Submission>(PrintErrorCode::Unsupported, "The selected printer does not support color");
    }
    co_return co_await Print({}, printer, std::move(document));
  }

private:
  Task<PrintResult<Submission>> Print(std::optional<WindowHandle> owner, UIPrinter* printer, Document document) {
    const auto geometry = RequestedGeometry(document.options.settings);
    if (!geometry.Succeeded()) {
      co_return PrintResult<Submission>::Failure(geometry.Error());
    }
    auto pdf = co_await BuildPdfAsync(document, geometry.Value());
    if (!pdf.Succeeded()) {
      co_return PrintResult<Submission>::Failure(std::move(pdf).Error());
    }
    co_return co_await Present(active_, std::move(owner), printer, std::move(document.options),
                               geometry.Value(), std::move(pdf).Value());
  }

  std::shared_ptr<std::atomic_bool> active_ = std::make_shared<std::atomic_bool>(false);
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<IosBackend>();
}

} // namespace huxerui::print::detail
