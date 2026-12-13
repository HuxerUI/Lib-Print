# Lib-Print

Lib-Print is a C++20 printing library for [HuxerUI](https://github.com/HuxerUI/HuxerUI) applications. It prints PDF,
PNG, JPEG, and application-drawn documents through the system or browser print interface. Supported destinations
can also accept direct submissions, including in-memory bitmaps. Applications link `HuxerUI::Print`.

## Integration

Use CMake 3.20 or later and load the HuxerUI SDK with `find_package(HuxerUI CONFIG REQUIRED)`. Add one of the following
calls after creating your application's CMake target.

### Git tag

Set `LIB_PRINT_TAG` to the plain name of an existing Lib-Print Git tag.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Print
    URL "https://github.com/HuxerUI/Lib-Print.git"
    TAG "${LIB_PRINT_TAG}"
)
```

### Git commit

Set `LIB_PRINT_COMMIT` to the full 40-character SHA of the Lib-Print commit you want to pin.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Print
    URL "https://github.com/HuxerUI/Lib-Print.git"
    COMMIT "${LIB_PRINT_COMMIT}"
)
```

Include `<huxerui/print.h>` to use the [public API](include/huxerui/print.h). Applications that depend on the mcpp
`Print` package can use `import Print;`.

## Quick start

Register `print::Install` once in `AppOptions::application_hooks`. Run the following coroutine in a HuxerUI
task associated with the calling window. It opens the print dialog for pages 2 through 4 of a PDF.

```cpp
#include <huxerui/print.h>

#include <utility>

using namespace huxerui;

Task<print::PrintResult<print::Submission>> PrintExcerpt(WindowHandle owner, FileReference pdf) {
  auto printing = UseService<print::PrintService>();
  co_return co_await printing->ShowDialogAsync(owner, std::move(pdf), {.pages = {{2, 4}}});
}
```

The [preview application](examples/preview/src/app.cpp) demonstrates printing an entire file or a PDF page range.
It opens the system print dialog by default and lets users select a printer for direct submission where supported.

## Print application content

A `PrintableDocument` supplies a paginator. It receives the paper and printable rectangle in points and returns one
`PagePainter` per page. This example draws a single-page report heading. A longer report can use the same geometry
to decide where each page ends.

```cpp
Task<print::PrintResult<print::Submission>> PrintReport(WindowHandle owner, std::string heading) {
  print::PrintableDocument document{
      .paginate = [heading = std::move(heading)](print::PageGeometry geometry) {
        print::PagePainter page = [area = geometry.printable_area, heading](PaintContext& paint) {
          paint.DrawText(area, heading, TextStyle{Font::System(18.0F), Color::Black()});
        };
        return print::PrintResult<std::vector<print::PagePainter>>::Success({std::move(page)});
      },
  };
  auto printing = UseService<print::PrintService>();
  co_return co_await printing->ShowDialogAsync(owner, std::move(document));
}
```

Pass the same document to `SubmitAsync(printer, document)` to print directly. Use a single multi-page document to
group output in one job, or reuse the printer for separate submissions when each document needs its own result.
`SubmitAsync(printer, bitmap)` submits one in-memory bitmap and fits it to the printable area by default. To print
it at a particular physical size, pass `Scaling::ActualSize` in the options and supply the width and height in
points as the last argument.

`ShowDialogAsync` opens the platform or browser print interface. macOS, iOS, and Android can request a new
layout when the selected paper changes, as can the Windows system preview. Linux and the Win32 fallback use the
settings returned by their print dialogs. Web prepares pages at the requested geometry or A4 by default and passes
them to the browser's print flow. Capture the document data by value or keep a shared snapshot so each pagination
reads the same content.

An application can show its own preview before calling `ShowDialogAsync`. For a `PrintableDocument`,
use the same paginator and page painters to draw the preview at the chosen geometry, for example with
`Drawing::RenderBitmap`. Print settings selected later can change the final page geometry.

## Document and job behavior

- Pass a HuxerUI `File` or `FileReference`. Lib-Print snapshots the file once per request and retains the
  `FileReference` provider grant while reading it. The file size limit is 256 MiB.
- Use `PrintOptions::pages` to select one-based, inclusive page ranges and `PrintOptions::scaling` to control
  placement. Ranges are validated against the source document. Overlapping ranges select each page once, in
  document order. `Scaling::ActualSize` uses image resolution metadata when available.
- Call `PrintService::QueryCapabilitiesAsync()` to discover which print operations are available. Where supported,
  use `SubmitAsync()` to send a file directly to a printer.
- `SubmissionOutcome::Accepted` confirms that the system accepted the submission. When `Submission::job` is present,
  use it to query job status or request cancellation where supported. On the web, `FlowOpened` reports a browser
  print event and the final submission outcome remains unknown.

## Platform support

| Platform | System flow | Direct submission and job tracking |
| --- | --- | --- |
| macOS | AppKit print sheet with native preview and a system PDF destination. | CUPS enumeration, settings, submission, status, and cancellation. |
| Windows | Windows system print preview with a Win32 print property sheet fallback. Use a system PDF queue for file output. PDF input needs Windows SDK C++/WinRT headers. | Windows spooler enumeration and direct submission with job status and cancellation. |
| Linux | GTK 4.14+ print dialog for printer and paper settings. The desktop backend determines file destinations. Use application-defined page ranges. | CUPS enumeration, settings, submission, status, and cancellation. |
| Android | System print preview with pagination and file placement updated for the selected paper and a PDF destination. | The application can query and cancel its own jobs. |
| iOS | UIKit print preview with pagination and file placement based on the selected paper. | System printer picker, available color and duplex information, and direct submission to the selected printer. |
| Web | Browser print for prepared pages. CMake packages PDF.js and its character maps locally for PDF input. | Browser-managed destinations and an observable print-flow event. |

Linux needs development packages for GTK 4.14+, CUPS, Cairo PDF, and Poppler GLib. Its mcpp build obtains compile and
link flags from the target's `pkg-config` environment. For an offline web CMake build, set the
`HUXERUI_PRINT_PDFJS_DIR` cache variable to an unpacked PDF.js distribution. Set the environment variable of the same
name when using mcpp for browser PDF input.

## License

[MIT](LICENSE)
