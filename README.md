# Lib-Print

Lib-Print is a C++20 printing library for [HuxerUI](https://github.com/HuxerUI/HuxerUI) applications. It prints existing
PDF, PNG, and JPEG files through the system or browser print interface and supports direct printer submission and
job management where available. Applications link `HuxerUI::Print`.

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
| macOS | AppKit sheet, with file placement based on the selected settings and a system PDF destination. | CUPS enumeration, settings, submission, status, and cancellation. |
| Windows | Win32 print property sheet for destination and paper settings. Use a system PDF queue for file output. PDF input needs Windows SDK C++/WinRT headers. | Windows spooler enumeration, settings, submission, status, and cancellation. |
| Linux | GTK 4.14+ print dialog for destination and paper settings. The desktop backend determines file destinations. Use application-defined page ranges. | CUPS enumeration, settings, submission, status, and cancellation. |
| Android | System print UI, with file placement updated for the selected paper and a PDF destination. | The application can query and cancel its own jobs. |
| iOS | UIKit print UI using a document prepared at the requested or default geometry. | System printer picker, available color and duplex information, and direct submission to the selected printer. |
| Web | Browser print for prepared pages. CMake packages PDF.js and its character maps locally for PDF input. | Browser-managed destinations and an observable print-flow event. |

Linux needs development packages for GTK 4.14+, CUPS, Cairo PDF, and Poppler GLib. Its mcpp build obtains compile and
link flags from the target's `pkg-config` environment. For an offline web CMake build, set the
`HUXERUI_PRINT_PDFJS_DIR` cache variable to an unpacked PDF.js distribution. Set the environment variable of the same
name when using mcpp for browser PDF input.

## Roadmap

Custom drawing and repagination for application-generated documents are planned once the HuxerUI SDK supports offscreen
rendering. See the [roadmap](ROADMAP.md).

## License

[MIT](LICENSE)
