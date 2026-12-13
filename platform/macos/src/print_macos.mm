#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include "../../../src/print_internal.h"
#include "../../cups/src/print_queue.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

#include <huxerui/macos/platform_registry.h>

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

// Native preview and output call the same page source. Only the selected sheet geometry invalidates recorded pages.
class MacPrintPages {
public:
  explicit MacPrintPages(Document document) : document_(std::move(document)) {
    const auto* file = std::get_if<FileSnapshot>(&document_.source);
    if (!file) return;
    if (file->format == FileFormat::Pdf) {
      const auto data = Data(*file->bytes);
      const CF<CGDataProviderRef> provider(data ? CGDataProviderCreateWithCFData(data.get()) : nullptr);
      pdf_.reset(provider ? CGPDFDocumentCreateWithProvider(provider.get()) : nullptr);
      if (!pdf_ || !CGPDFDocumentIsUnlocked(pdf_.get()) || !CGPDFDocumentAllowsPrinting(pdf_.get())) {
        input_error_ = PrintError{PrintErrorCode::InvalidDocument, "The PDF is unreadable, locked, or disallows printing"};
      }
    } else {
      const auto source = OpenImage(*file->bytes);
      image_.reset(source ? CGImageSourceCreateImageAtIndex(source.get(), 0, nullptr) : nullptr);
      if (!image_) {
        input_error_ = PrintError{PrintErrorCode::InvalidDocument, "The source image could not be decoded"};
      } else {
        image_size_ = ImageSize(source.get(), image_.get());
      }
    }
    if (!input_error_) {
      auto selected = SelectPages(pdf_ ? CGPDFDocumentGetNumberOfPages(pdf_.get()) : 1, document_.options.pages);
      if (selected.Succeeded()) selected_ = std::move(selected).Value();
      else input_error_ = std::move(selected).Error();
    }
    error_ = input_error_;
  }

  std::size_t Prepare(PrintResult<PageGeometry> geometry) {
    if (input_error_) return 0;
    if (!geometry.Succeeded()) {
      geometry_.reset();
      error_ = std::move(geometry).Error();
      return 0;
    }
    const auto page = geometry.Value();
    if (geometry_ && geometry_->paper_size == page.paper_size && geometry_->printable_area == page.printable_area &&
        geometry_->orientation == page.orientation) return Count();

    geometry_ = page;
    error_.reset();
    painters_.clear();
    drawings_.clear();
    try {
      if (const auto* printable = std::get_if<PrintableDocument>(&document_.source)) {
        auto pages = SelectPainters(*printable, page, document_.options.pages);
        if (!pages.Succeeded()) {
          error_ = std::move(pages).Error();
        } else {
          painters_ = std::move(pages).Value();
          drawings_.resize(painters_.size());
        }
      }
    } catch (const std::exception& error) {
      error_ = PrintError{PrintErrorCode::RenderFailed, error.what()};
    } catch (...) {
      error_ = PrintError{PrintErrorCode::RenderFailed, "The print paginator failed"};
    }
    return Count();
  }

  std::size_t Count() const {
    return error_ || !geometry_ ? 0 : painters_.empty() ? selected_.size() : painters_.size();
  }

  const std::optional<PrintError>& Error() const { return error_; }

  // The caller provides a context whose origin is the upper-left corner of the sheet.
  void Draw(CGContextRef context, std::size_t index) {
    if (!context || index >= Count()) return;
    CGContextSaveGState(context);
    CGContextClipToRect(context, QuartzRect(geometry_->printable_area));
    try {
      if (pdf_) {
        DrawPdf(context, selected_[index]);
      } else if (image_) {
        DrawImage(context, image_.get(), PlacePage(image_size_, geometry_->printable_area, document_.options.scaling));
      } else {
        DrawGenerated(context, index);
      }
    } catch (const std::exception& error) {
      error_ = PrintError{PrintErrorCode::RenderFailed, error.what()};
    } catch (...) {
      error_ = PrintError{PrintErrorCode::RenderFailed, "The print page painter failed"};
    }
    CGContextRestoreGState(context);
  }

private:
  void DrawPdf(CGContextRef context, std::size_t index) {
    const auto page = CGPDFDocumentGetPage(pdf_.get(), index);
    if (!page) {
      error_ = PrintError{PrintErrorCode::InvalidDocument, "A selected PDF page could not be opened"};
      return;
    }
    const auto crop = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
    Size size{static_cast<float>(crop.size.width), static_cast<float>(crop.size.height)};
    if (CGPDFPageGetRotationAngle(page) % 180 != 0) std::swap(size.width, size.height);
    if (size.width <= 0 || size.height <= 0 || !std::isfinite(size.width) || !std::isfinite(size.height)) {
      error_ = PrintError{PrintErrorCode::InvalidDocument, "A PDF page reports invalid dimensions"};
      return;
    }
    auto target = PlacePage(size, geometry_->printable_area, document_.options.scaling);
    target.y = geometry_->paper_size.height - target.y - target.height;
    CGContextTranslateCTM(context, 0, geometry_->paper_size.height);
    CGContextScaleCTM(context, 1, -1);
    CGContextConcatCTM(context, CGPDFPageGetDrawingTransform(page, kCGPDFCropBox, QuartzRect(target), 0, true));
    CGContextDrawPDFPage(context, page);
  }

  void DrawGenerated(CGContextRef context, std::size_t index) {
    auto& drawing = drawings_[index];
    if (!drawing) drawing.emplace(RecordPage(painters_[index], *geometry_));
    const auto rendered = ReplayPage(*drawing, geometry_->paper_size);
    if (!rendered.Succeeded()) {
      error_ = rendered.Error();
      return;
    }
    const auto& bitmap = rendered.Value();
    const auto data = Data(bitmap.Pixels());
    const CF<CGDataProviderRef> provider(data ? CGDataProviderCreateWithCFData(data.get()) : nullptr);
    const CF<CGColorSpaceRef> colors(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
    const CF<CGImageRef> image(provider && colors ? CGImageCreate(bitmap.PixelWidth(), bitmap.PixelHeight(),
        8, 32, static_cast<std::size_t>(bitmap.PixelWidth()) * 4, colors.get(),
        static_cast<CGBitmapInfo>(kCGImageAlphaLast | kCGBitmapByteOrder32Big), provider.get(), nullptr, true,
        kCGRenderingIntentDefault) : nullptr);
    if (!image) {
      error_ = PrintError{PrintErrorCode::RenderFailed, "Could not create an image for the print page"};
      return;
    }
    DrawImage(context, image.get(), {0, 0, geometry_->paper_size.width, geometry_->paper_size.height});
  }

  Document document_;
  CF<CGPDFDocumentRef> pdf_;
  CF<CGImageRef> image_;
  Size image_size_{};
  std::optional<PrintError> input_error_;
  std::optional<PrintError> error_;
  std::optional<PageGeometry> geometry_;
  std::vector<std::size_t> selected_;
  std::vector<PagePainter> painters_;
  std::vector<std::optional<Drawing>> drawings_;
};

} // namespace
} // namespace huxerui::print::detail

@interface HUXPrintPanelDelegate : NSObject
- (instancetype)initWithCompletion:(void (^)(BOOL))completion;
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

@interface HUXPrintView : NSView
- (instancetype)initWithPages:(std::shared_ptr<huxerui::print::detail::MacPrintPages>)pages
                      settings:(NSPrintInfo*)info margins:(std::optional<huxerui::print::Margins>)margins;
@property(nonatomic, readonly) BOOL beganPrinting;
@end

@implementation HUXPrintView {
  std::shared_ptr<huxerui::print::detail::MacPrintPages> pages_;
  NSPrintInfo* defaults_;
  std::optional<huxerui::print::Margins> margins_;
  huxerui::Rect area_;
  CGFloat paperHeight_;
  BOOL beganPrinting_;
}

- (instancetype)initWithPages:(std::shared_ptr<huxerui::print::detail::MacPrintPages>)pages
                      settings:(NSPrintInfo*)info margins:(std::optional<huxerui::print::Margins>)margins {
  self = [super initWithFrame:NSMakeRect(0, 0, info.paperSize.width, info.paperSize.height)];
  if (self) {
    pages_ = std::move(pages);
    defaults_ = info;
    margins_ = margins;
  }
  return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)beganPrinting { return beganPrinting_; }

- (BOOL)knowsPageRange:(NSRangePointer)range {
  using namespace huxerui;
  using namespace huxerui::print;
  NSPrintInfo* info = NSPrintOperation.currentOperation.printInfo ?: defaults_;
  const auto paper = info.paperSize;
  const auto imageable = info.imageablePageBounds;
  auto geometry = huxerui::print::detail::ResolveGeometry(
      {static_cast<float>(paper.width), static_cast<float>(paper.height)},
      {static_cast<float>(imageable.origin.x), static_cast<float>(paper.height - NSMaxY(imageable)),
       static_cast<float>(imageable.size.width), static_cast<float>(imageable.size.height)},
      info.orientation == NSPaperOrientationLandscape ? Orientation::Landscape : Orientation::Portrait, margins_);
  if (geometry.Succeeded()) {
    area_ = geometry.Value().printable_area;
    paperHeight_ = paper.height;
  }
  const auto count = pages_->Prepare(std::move(geometry));
  *range = NSMakeRange(1, count);
  if (count) {
    const auto size = NSMakeSize(area_.width, static_cast<CGFloat>(area_.height) * count);
    if (!NSEqualSizes(self.frame.size, size)) [self setFrameSize:size];
  }
  return YES;
}

- (NSRect)rectForPage:(NSInteger)number {
  if (number < 1 || static_cast<std::size_t>(number) > pages_->Count()) return NSZeroRect;
  return NSMakeRect(0, area_.height * static_cast<CGFloat>(number - 1), area_.width, area_.height);
}

- (NSPoint)locationOfPrintRect:(NSRect)rect {
  (void)rect;
  return NSMakePoint(area_.x, paperHeight_ - area_.y - area_.height);
}

- (void)beginDocument {
  if (![NSPrintOperation.currentOperation.printInfo.jobDisposition isEqualToString:NSPrintPreviewJob]) {
    beganPrinting_ = YES;
  }
  [super beginDocument];
}

- (void)drawRect:(NSRect)dirty {
  CGContextRef context = NSGraphicsContext.currentContext.CGContext;
  if (!context || pages_->Count() == 0) return;
  const auto number = NSPrintOperation.currentOperation.currentPage;
  const auto index = number > 0 ? static_cast<std::size_t>(number - 1)
      : static_cast<std::size_t>(std::max<CGFloat>(0, std::floor(NSMinY(dirty) / area_.height)));
  CGContextSaveGState(context);
  CGContextTranslateCTM(context, -area_.x, static_cast<CGFloat>(index) * area_.height - area_.y);
  pages_->Draw(context, index);
  CGContextRestoreGState(context);
}

@end

namespace huxerui::print::detail {
namespace {

void DrawImagePage(CGContextRef context, CGImageRef image, const PageGeometry& geometry, Rect target) {
  CGPDFContextBeginPage(context, nullptr);
  CGContextTranslateCTM(context, 0, geometry.paper_size.height);
  CGContextScaleCTM(context, 1, -1);
  CGContextClipToRect(context, QuartzRect(geometry.printable_area));
  DrawImage(context, image, target);
  CGPDFContextEndPage(context);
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

Task<PrintResult<Submission>> ShowNativePreview(WindowHandle owner, Document document) {
  using Outcome = PrintResult<Submission>;
  NSPrintInfo* info = NSPrintInfo.sharedPrintInfo.copy;
  ApplySettings(info, document.options.settings);
  info.horizontallyCentered = NO;
  info.verticallyCentered = NO;
  info.dictionary[NSPrintScalingFactor] = @1;
  auto title = document.options.title;
  const auto margins = document.options.settings.margins;
  auto pages = std::make_shared<MacPrintPages>(std::move(document));
  if (pages->Error()) co_return Outcome::Failure(*pages->Error());

  co_return co_await AwaitCallback<Outcome>(
      [owner, info, title = std::move(title), margins, pages](
          CallbackCompletion<Outcome> completion) -> std::function<void()> {
    NSWindow* window = macos::GetPlatformWindow(owner);
    if (!window) {
      completion.Complete(Failure<Submission>(PrintErrorCode::Unavailable, "The originating print window has closed"));
      return {};
    }
    if (window.attachedSheet) {
      completion.Complete(Failure<Submission>(PrintErrorCode::Busy, "The print window already has a sheet"));
      return {};
    }

    HUXPrintView* view = [[HUXPrintView alloc] initWithPages:pages settings:info margins:margins];
    NSPrintOperation* operation = [NSPrintOperation printOperationWithView:view printInfo:info];
    if (!operation) {
      completion.Complete(Failure<Submission>(PrintErrorCode::Unavailable, "Could not create the system print operation"));
      return {};
    }
    operation.jobTitle = String(title) ?: @"Print document";
    operation.showsPrintPanel = YES;
    operation.showsProgressPanel = YES;
    operation.canSpawnSeparateThread = NO;
    operation.printPanel.options = NSPrintPanelShowsPreview | NSPrintPanelShowsCopies |
                                   NSPrintPanelShowsPaperSize | NSPrintPanelShowsOrientation;
    __block HUXPrintPanelDelegate* delegate = nil;
    delegate = [[HUXPrintPanelDelegate alloc] initWithCompletion:^(BOOL accepted) {
      if (!accepted && [operation.printInfo.jobDisposition isEqualToString:NSPrintCancelJob]) {
        completion.Complete(Outcome::Success({SubmissionOutcome::Cancelled, {}}));
      } else if ((accepted || view.beganPrinting) && pages->Error()) {
        completion.Complete(Outcome::Failure(*pages->Error()));
      } else if (accepted) {
        completion.Complete(Outcome::Success({SubmissionOutcome::Accepted, {}}));
      } else if (!view.beganPrinting) {
        completion.Complete(Outcome::Success({SubmissionOutcome::Cancelled, {}}));
      } else {
        completion.Complete(Failure<Submission>(PrintErrorCode::PlatformFailure, "The system print operation failed"));
      }
      delegate = nil;
    }];
    [operation runOperationModalForWindow:window delegate:delegate
                           didRunSelector:@selector(operationDidRun:success:contextInfo:) contextInfo:nullptr];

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
    return ShowNativePreview(std::move(owner), std::move(document));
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
