# Lib-Print Roadmap

## Current release

Print existing PDF, PNG, and JPEG files supplied through HuxerUI's `File` or `FileReference`. The library handles page selection, placement on paper, system print presentation, and direct submission or job management where the platform provides them.

## Application-generated documents

Add custom page drawing and pagination after the HuxerUI SDK provides a supported offscreen text layout and paint replay capability. This will cover documents such as reports, invoices, and tables drawn from application data.

- Pass the selected paper size, orientation, and printable area to the paginator so applications can lay out content again when those settings change.
- Use the same document and layout snapshot for preview and output.
- Use the SDK's threading and resource ownership contract to keep large documents responsive and support cancellation during preparation.
