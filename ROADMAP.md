# Lib-Print Roadmap

## Current scope

- Print PDF, PNG, and JPEG files supplied through HuxerUI's `File` or `FileReference`.
- Paginate and draw application documents using the SDK's offscreen renderer. Applications receive the paper and printable rectangle and supply one painter per page.
- Use the system print dialog or submit directly to a selected printer where supported. Reuse that printer for batch submissions, and submit single-page bitmaps directly from memory.

## Future layout and output

- Repaginate during native print setup on platforms that report changes to the selected paper and printable area.
- Reuse the same pagination result for application preview and print output.
- Preserve vectors and text when a PDF-capable drawing target is available.
