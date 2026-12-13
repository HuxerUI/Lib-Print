package org.huxerui.lib.print;

import android.app.Activity;
import android.content.Context;
import android.content.ContextWrapper;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.pdf.PdfDocument;
import android.graphics.pdf.PdfRenderer;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.Handler;
import android.os.Looper;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.print.PageRange;
import android.print.PrintAttributes;
import android.print.PrintDocumentAdapter;
import android.print.PrintDocumentInfo;
import android.print.PrintJob;
import android.print.PrintJobId;
import android.print.PrintManager;
import android.util.Base64;
import android.util.Log;

import org.huxerui.HuxerUIBufferReference;
import org.huxerui.HuxerUIPlatformChannel;
import org.huxerui.HuxerUIPlatformModule;
import org.huxerui.HuxerUIView;
import org.huxerui.PlatformPayload;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.channels.FileChannel;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class PrintModule implements HuxerUIPlatformModule {
    public static final class WindowFactory implements HuxerUIPlatformModule.WindowFactory {
        @Override public HuxerUIPlatformModule create(HuxerUIView view, PlatformPayload options,
                HuxerUIPlatformChannel.Events events) {
            return new PrintModule(view.getContext(), activityFor(view.getContext()));
        }
    }

    public static final class AppFactory implements HuxerUIPlatformModule.Factory {
        @Override public HuxerUIPlatformModule create(Context context, PlatformPayload options,
                HuxerUIPlatformChannel.Events events) {
            return new PrintModule(context, null);
        }
    }

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final ExecutorService WORKER = Executors.newFixedThreadPool(2);
    private static final int RASTER_PAGES_FORMAT = 3;

    private final Context context;
    private final Activity activity;
    private final PrintManager manager;
    private Adapter adapter;
    private PrintJob job;
    private boolean accepted;

    private PrintModule(Context context, Activity activity) {
        this.context = context.getApplicationContext();
        this.activity = activity;
        manager = (PrintManager) context.getSystemService(Context.PRINT_SERVICE);
    }

    @Override public HuxerUIPlatformChannel.Cancellation invoke(String method, PlatformPayload input,
            HuxerUIPlatformChannel.Result result) {
        try {
            if (manager == null) {
                result.fail("print/unavailable", "System printing is unavailable", PlatformPayload.nullValue());
            } else if (method.equals("start")) {
                return start(input, result);
            } else if (method.equals("poll")) {
                poll(result);
            } else if (method.equals("layout")) {
                adapter.completeLayout(input.fields());
                result.complete(PlatformPayload.nullValue());
            } else if (method.equals("query") || method.equals("cancel")) {
                final PrintJob selected = find(input.requireString());
                if (method.equals("query")) {
                    result.complete(PlatformPayload.string(status(selected)));
                } else if (selected == null) {
                    result.fail("print/unavailable", "The print job is unavailable", PlatformPayload.nullValue());
                } else {
                    selected.cancel();
                    result.complete(PlatformPayload.nullValue());
                }
            } else {
                result.fail("print/unavailable", "Unknown print operation", PlatformPayload.nullValue());
            }
        } catch (RuntimeException error) {
            result.fail("print/system", diagnostic(error), PlatformPayload.nullValue());
        }
        return null;
    }

    @Override public void dispose() {
        if (adapter != null && !accepted) {
            adapter.stop();
        }
    }

    private HuxerUIPlatformChannel.Cancellation start(PlatformPayload input, HuxerUIPlatformChannel.Result result) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            result.fail("print/unavailable", "The originating print activity has closed", PlatformPayload.nullValue());
            return null;
        }
        final Map<String, PlatformPayload> fields = input.fields();
        final PrintAttributes.Builder defaults = new PrintAttributes.Builder();
        final boolean landscape = fields.containsKey("landscape") && fields.get("landscape").requireBoolean();
        if (fields.containsKey("width")) {
            PrintAttributes.MediaSize media = new PrintAttributes.MediaSize("huxerui-paper", "Document paper size",
                    Math.max(1, Math.round((float) (fields.get("width").requireDouble() * 1000 / 72))),
                    Math.max(1, Math.round((float) (fields.get("height").requireDouble() * 1000 / 72))));
            defaults.setMediaSize(landscape ? media.asLandscape() : media.asPortrait());
        } else if (fields.containsKey("landscape")) {
            defaults.setMediaSize(landscape ? PrintAttributes.MediaSize.UNKNOWN_LANDSCAPE
                                            : PrintAttributes.MediaSize.UNKNOWN_PORTRAIT);
        }
        if (fields.containsKey("color")) {
            defaults.setColorMode(fields.get("color").requireBoolean()
                    ? PrintAttributes.COLOR_MODE_COLOR : PrintAttributes.COLOR_MODE_MONOCHROME);
        }
        if (fields.containsKey("duplex")) {
            final int sides = (int) fields.get("duplex").requireInt64();
            defaults.setDuplexMode(sides == 1 ? PrintAttributes.DUPLEX_MODE_LONG_EDGE : sides == 2
                    ? PrintAttributes.DUPLEX_MODE_SHORT_EDGE : PrintAttributes.DUPLEX_MODE_NONE);
        }
        final Adapter prepared = new Adapter(context.getCacheDir(), fields);
        final PrintAttributes initial = defaults.build();
        adapter = prepared;
        if (prepared.format == RASTER_PAGES_FORMAT) {
            MAIN.post(() -> {
                if (!prepared.stopped) openSystemDialog(prepared, initial, result);
            });
            return prepared::stop;
        }
        final HuxerUIBufferReference source = fields.get("source").requireBufferReference();
        try {
            WORKER.execute(() -> {
                String failureCode = "print/system";
                try {
                    try (HuxerUIBufferReference retained = source) {
                        prepared.stageSource(retained);
                    }
                    if (prepared.stopped) return;
                    failureCode = "print/document";
                    final List<Integer> selection = prepared.sourcePages();
                    MAIN.post(() -> {
                        if (prepared.stopped) return;
                        prepared.selected = selection;
                        openSystemDialog(prepared, initial, result);
                    });
                } catch (Exception error) {
                    final String code = error instanceof IndexOutOfBoundsException ? "print/range" : failureCode;
                    MAIN.post(() -> {
                        if (prepared.stopped) return;
                        prepared.stop();
                        result.fail(code, diagnostic(error), PlatformPayload.nullValue());
                    });
                }
            });
        } catch (RuntimeException error) {
            source.close();
            throw error;
        }
        return prepared::stop;
    }

    private void openSystemDialog(Adapter prepared, PrintAttributes attributes, HuxerUIPlatformChannel.Result result) {
        if (activity.isFinishing() || activity.isDestroyed()) {
            prepared.stop();
            result.fail("print/unavailable", "The originating print activity has closed", PlatformPayload.nullValue());
            return;
        }
        try {
            job = manager.print(prepared.title, prepared, attributes);
            result.complete(PlatformPayload.string(encodeId(job.getId())));
        } catch (RuntimeException error) {
            prepared.stop();
            result.fail("print/system", diagnostic(error), PlatformPayload.nullValue());
        }
    }

    private void poll(HuxerUIPlatformChannel.Result result) {
        final String current = status(job);
        if (adapter.failure != null && adapter.finished && !current.equals("cancelled")) {
            result.fail("print/system", adapter.failure, PlatformPayload.nullValue());
        } else if (current.equals("cancelled")) {
            phase(result, "cancelled");
        } else if (current.equals("queued") || current.equals("printing") || current.equals("completed") ||
                   current.equals("blocked")) {
            accepted = true;
            phase(result, "accepted");
        } else if (current.equals("failed")) {
            result.fail("print/system", "The system rejected the print job", PlatformPayload.nullValue());
        } else if (adapter.finished && System.nanoTime() - adapter.finishedAt > 1000000000L) {
            phase(result, "unknown");
        } else {
            final PlatformPayload layout = adapter.nextLayout();
            if (layout == null) phase(result, "waiting");
            else result.complete(layout);
        }
    }

    private PrintJob find(String id) {
        final byte[] bytes = Base64.decode(id, Base64.NO_WRAP);
        final Parcel parcel = Parcel.obtain();
        try {
            parcel.unmarshall(bytes, 0, bytes.length);
            parcel.setDataPosition(0);
            final PrintJobId decoded = PrintJobId.CREATOR.createFromParcel(parcel);
            for (PrintJob record : manager.getPrintJobs()) {
                if (record.getId().equals(decoded)) return record;
            }
            return null;
        } finally {
            parcel.recycle();
        }
    }

    private static String encodeId(PrintJobId id) {
        final Parcel parcel = Parcel.obtain();
        try {
            id.writeToParcel(parcel, 0);
            return Base64.encodeToString(parcel.marshall(), Base64.NO_WRAP);
        } finally {
            parcel.recycle();
        }
    }

    private static String status(PrintJob job) {
        if (job == null) return "unknown";
        if (job.isCancelled()) return "cancelled";
        if (job.isCompleted()) return "completed";
        if (job.isFailed()) return "failed";
        if (job.isBlocked()) return "blocked";
        if (job.isStarted()) return "printing";
        if (job.isQueued()) return "queued";
        return "pending";
    }

    private static void phase(HuxerUIPlatformChannel.Result result, String phase) {
        result.complete(PlatformPayload.object(Collections.singletonMap("phase", PlatformPayload.string(phase))));
    }

    private static String diagnostic(Exception error) {
        return error.getMessage() == null ? error.getClass().getSimpleName() : error.getMessage();
    }

    private static Activity activityFor(Context context) {
        while (context instanceof ContextWrapper) {
            if (context instanceof Activity) return (Activity) context;
            final Context next = ((ContextWrapper) context).getBaseContext();
            if (next == context) break;
            context = next;
        }
        return null;
    }

    private static float points(int mils) {
        return mils * 72.0f / 1000.0f;
    }

    private static final class Layout {
        final boolean preview;
        final float width;
        final float height;
        final RectF area;

        Layout(PrintAttributes attributes, boolean preview) {
            this.preview = preview;
            final PrintAttributes.MediaSize paper = attributes.getMediaSize();
            final PrintAttributes.Margins margins = attributes.getMinMargins();
            width = points(paper.getWidthMils());
            height = points(paper.getHeightMils());
            area = new RectF(points(margins.getLeftMils()), points(margins.getTopMils()),
                    width - points(margins.getRightMils()), height - points(margins.getBottomMils()));
        }

        boolean sameGeometry(Layout other) {
            return width == other.width && height == other.height && area.equals(other.area);
        }
    }

    private static final class LayoutRequest {
        final long revision;
        final Layout layout;
        final CancellationSignal signal;
        final PrintDocumentAdapter.LayoutResultCallback callback;
        boolean sent;

        LayoutRequest(long revision, Layout layout, CancellationSignal signal,
                      PrintDocumentAdapter.LayoutResultCallback callback) {
            this.revision = revision;
            this.layout = layout;
            this.signal = signal;
            this.callback = callback;
        }
    }

    private static final class GeneratedPages {
        final File file;
        final List<PlatformPayload> ends;
        final Layout layout;
        private int references = 1;

        GeneratedPages(File file, List<PlatformPayload> ends, Layout layout) {
            this.file = file;
            this.ends = ends;
            this.layout = layout;
        }

        synchronized void retain() {
            ++references;
        }

        synchronized void release() {
            if (--references == 0) file.delete();
        }
    }

    private static final class Adapter extends PrintDocumentAdapter {
        final File cache;
        final boolean actual;
        final int format;
        final String title;
        final List<PlatformPayload> ranges;
        final RectF margins;
        final float dpiX;
        final float dpiY;
        int imageWidth;
        int imageHeight;
        volatile Layout finalLayout;
        private LayoutRequest pendingLayout;
        private GeneratedPages generated;
        private long revision;
        List<Integer> selected = Collections.emptyList();
        volatile boolean stopped;
        private volatile File source;
        boolean finished;
        long finishedAt;
        String failure;

        Adapter(File cache, Map<String, PlatformPayload> fields) {
            this.cache = cache;
            format = (int) fields.get("format").requireInt64();
            actual = fields.get("actual").requireBoolean();
            title = fields.get("title").requireString();
            ranges = fields.get("pages").elements();
            margins = new RectF((float) fields.get("left").requireDouble(), (float) fields.get("top").requireDouble(),
                    (float) fields.get("right").requireDouble(), (float) fields.get("bottom").requireDouble());
            final boolean hasDpi = fields.containsKey("dpiX");
            dpiX = hasDpi ? (float) fields.get("dpiX").requireDouble() : 96;
            dpiY = hasDpi ? (float) fields.get("dpiY").requireDouble() : 96;
        }

        @Override public void onLayout(PrintAttributes oldAttributes, PrintAttributes attributes,
                CancellationSignal signal, LayoutResultCallback callback, Bundle extras) {
            cancelPendingLayout();
            finalLayout = null;
            if (signal.isCanceled() || stopped) {
                callback.onLayoutCancelled();
                return;
            }
            if (attributes.getMediaSize() == null || attributes.getMinMargins() == null) {
                callback.onLayoutFailed("The print destination did not provide page geometry");
                return;
            }
            final Layout layout = new Layout(attributes, extras != null && extras.getBoolean(EXTRA_PRINT_PREVIEW));
            failure = null;
            if (format == RASTER_PAGES_FORMAT && (generated == null || !generated.layout.sameGeometry(layout))) {
                pendingLayout = new LayoutRequest(++revision, layout, signal, callback);
                return;
            }
            finalLayout = layout;
            finishLayout(callback, format != RASTER_PAGES_FORMAT);
        }

        private void finishLayout(LayoutResultCallback callback, boolean changed) {
            final PrintDocumentInfo info = new PrintDocumentInfo.Builder(title)
                    .setContentType(PrintDocumentInfo.CONTENT_TYPE_DOCUMENT).setPageCount(selected.size()).build();
            callback.onLayoutFinished(info, changed);
        }

        private void cancelPendingLayout() {
            final LayoutRequest request = pendingLayout;
            if (request != null) {
                pendingLayout = null;
                request.callback.onLayoutCancelled();
            }
        }

        PlatformPayload nextLayout() {
            final LayoutRequest request = pendingLayout;
            if (request == null) return null;
            if (request.signal.isCanceled()) {
                cancelPendingLayout();
                return null;
            }
            if (request.sent) return null;
            request.sent = true;
            final Layout layout = request.layout;
            final Map<String, PlatformPayload> fields = new HashMap<>();
            fields.put("phase", PlatformPayload.string("layout"));
            fields.put("revision", PlatformPayload.int64(request.revision));
            fields.put("width", PlatformPayload.doubleValue(layout.width));
            fields.put("height", PlatformPayload.doubleValue(layout.height));
            fields.put("left", PlatformPayload.doubleValue(layout.area.left));
            fields.put("top", PlatformPayload.doubleValue(layout.area.top));
            fields.put("areaWidth", PlatformPayload.doubleValue(layout.area.width()));
            fields.put("areaHeight", PlatformPayload.doubleValue(layout.area.height()));
            return PlatformPayload.object(fields);
        }

        void completeLayout(Map<String, PlatformPayload> fields) {
            final LayoutRequest request = pendingLayout;
            if (request == null || request.revision != fields.get("revision").requireInt64()) return;
            if (request.signal.isCanceled()) {
                cancelPendingLayout();
                return;
            }
            if (fields.containsKey("failure")) {
                rejectLayout(request, fields.get("failure").requireString());
                return;
            }
            final List<PlatformPayload> ends = fields.get("rasterPageEnds").elements();
            final HuxerUIBufferReference source = fields.get("source").requireBufferReference();
            try {
                WORKER.execute(() -> {
                    try (HuxerUIBufferReference retained = source) {
                        final File file = stage(retained, request.signal);
                        MAIN.post(() -> acceptLayout(request, new GeneratedPages(file, ends, request.layout)));
                    } catch (Exception error) {
                        MAIN.post(() -> rejectLayout(request, diagnostic(error)));
                    }
                });
            } catch (RuntimeException error) {
                source.close();
                rejectLayout(request, diagnostic(error));
            }
        }

        private void acceptLayout(LayoutRequest request, GeneratedPages pages) {
            if (pendingLayout != request || stopped || request.signal.isCanceled()) {
                pages.release();
                if (pendingLayout == request) cancelPendingLayout();
                return;
            }
            if (generated != null) generated.release();
            generated = pages;
            pendingLayout = null;
            finalLayout = request.layout;
            failure = null;
            final List<Integer> selection = new ArrayList<>(pages.ends.size());
            for (int i = 0; i < pages.ends.size(); ++i) selection.add(i);
            selected = selection;
            finishLayout(request.callback, true);
        }

        private void rejectLayout(LayoutRequest request, String message) {
            if (pendingLayout != request) return;
            if (request.signal.isCanceled()) {
                cancelPendingLayout();
                return;
            }
            pendingLayout = null;
            failure = message;
            request.callback.onLayoutFailed(message);
        }

        void stop() {
            final File file;
            synchronized (this) {
                stopped = true;
                file = source;
                source = null;
            }
            if (file != null) file.delete();
            cancelPendingLayout();
            if (generated != null) {
                generated.release();
                generated = null;
            }
        }

        @Override public void onFinish() {
            finished = true;
            finishedAt = System.nanoTime();
            stop();
        }

        private List<Integer> sourcePages() throws Exception {
            final File file = sourceFile();
            int count = 1;
            if (format == 0) {
                try (PdfRenderer renderer = openPdf(file)) {
                    count = renderer.getPageCount();
                }
            } else {
                final BitmapFactory.Options bounds = new BitmapFactory.Options();
                bounds.inJustDecodeBounds = true;
                BitmapFactory.decodeFile(file.getPath(), bounds);
                if (bounds.outWidth <= 0 || bounds.outHeight <= 0) throw new IllegalArgumentException("Invalid image");
                imageWidth = bounds.outWidth;
                imageHeight = bounds.outHeight;
            }
            if (count <= 0) throw new IllegalArgumentException("The print document has no pages");
            final List<Integer> result = new ArrayList<>();
            for (int i = 0; i < ranges.size(); i += 2) {
                if (ranges.get(i + 1).requireInt64() > count) {
                    throw new IndexOutOfBoundsException("A selected page is outside the print document");
                }
            }
            for (int i = 0; i < count; ++i) {
                if (ranges.isEmpty()) {
                    result.add(i);
                } else {
                    for (int j = 0; j < ranges.size(); j += 2) {
                        if (i + 1 >= ranges.get(j).requireInt64() && i + 1 <= ranges.get(j + 1).requireInt64()) {
                            result.add(i);
                            break;
                        }
                    }
                }
            }
            return result;
        }

        private void stageSource(HuxerUIBufferReference buffer) throws IOException {
            final File file = stage(buffer, null);
            synchronized (this) {
                if (!stopped) {
                    source = file;
                    return;
                }
            }
            file.delete();
        }

        private File stage(HuxerUIBufferReference buffer, CancellationSignal signal) throws IOException {
            final File file = File.createTempFile("huxerui-print-", ".tmp", cache);
            boolean retained = false;
            try {
                try (FileOutputStream output = new FileOutputStream(file)) {
                    final FileChannel channel = output.getChannel();
                    buffer.withBuffer(bytes -> {
                        try {
                            while (!stopped && (signal == null || !signal.isCanceled()) && bytes.hasRemaining()) {
                                channel.write(bytes);
                            }
                        } catch (IOException error) {
                            throw new IllegalStateException(diagnostic(error), error);
                        }
                    });
                }
                if (stopped || (signal != null && signal.isCanceled())) {
                    throw new IOException("Print preparation stopped");
                }
                retained = true;
                return file;
            } finally {
                if (!retained) file.delete();
            }
        }

        private File sourceFile() throws IOException {
            final File file = source;
            if (file == null) throw new IOException("The print source is unavailable");
            return file;
        }

        private static PdfRenderer openPdf(File file) throws Exception {
            final ParcelFileDescriptor fd = ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
            try {
                return new PdfRenderer(fd);
            } catch (Exception error) {
                fd.close();
                throw error;
            }
        }

        @Override public void onWrite(PageRange[] requested, ParcelFileDescriptor destination, CancellationSignal signal,
                                      WriteResultCallback callback) {
            final Layout current = finalLayout;
            final List<Integer> filePages = selected;
            final GeneratedPages raster = generated;
            if (raster != null) raster.retain();
            WORKER.execute(() -> {
                try {
                    final List<PageRange> written;
                    try (FileOutputStream output = new ParcelFileDescriptor.AutoCloseOutputStream(destination)) {
                        if (current == null) throw new IllegalStateException("The print document has no current layout");
                        written = writePages(current, requested, filePages, raster, signal, output);
                    }
                    MAIN.post(() -> {
                        if (signal.isCanceled() || stopped || current != finalLayout) callback.onWriteCancelled();
                        else if (written.isEmpty()) callback.onWriteFailed("No requested pages are available");
                        else callback.onWriteFinished(written.toArray(new PageRange[0]));
                    });
                } catch (Exception error) {
                    MAIN.post(() -> {
                        if (signal.isCanceled() || stopped || current != finalLayout) callback.onWriteCancelled();
                        else {
                            Log.w("HuxerUIPrint", "Could not write the prepared print pages", error);
                            failure = diagnostic(error);
                            callback.onWriteFailed(failure);
                        }
                    });
                } finally {
                    if (raster != null) raster.release();
                }
            });
        }

        private List<PageRange> writePages(Layout current, PageRange[] requested, List<Integer> filePages,
                GeneratedPages raster, CancellationSignal signal, FileOutputStream output) throws Exception {
            final File file = raster != null ? raster.file : sourceFile();
            final Bitmap image = format != 0 && format != RASTER_PAGES_FORMAT ? decodeImage(file) : null;
            final List<PageRange> written = new ArrayList<>();
            final PdfDocument document = new PdfDocument();
            try (PdfRenderer pdf = format == 0 ? openPdf(file) : null) {
                final int count = filePages.size();
                boolean writeAll = false;
                for (PageRange range : requested) {
                    if (PageRange.ALL_PAGES.equals(range)) {
                        writeAll = true;
                        break;
                    }
                    if (range.getEnd() >= count) {
                        if (!current.preview) throw new IndexOutOfBoundsException("Select pages from the current print layout");
                        // The spooler can still hold page indices from the previous preview layout.
                        writeAll = true;
                        break;
                    }
                }
                for (int index = 0; index < count; ++index) {
                    if (signal.isCanceled() || stopped || current != finalLayout) break;
                    boolean select = writeAll;
                    for (PageRange range : requested) {
                        if (range.getStart() <= index && range.getEnd() >= index) {
                            select = true;
                            break;
                        }
                    }
                    if (!select) continue;
                    final PdfDocument.Page page = document.startPage(new PdfDocument.PageInfo.Builder(
                            Math.max(1, Math.round(current.width)), Math.max(1, Math.round(current.height)), index).create());
                    try {
                        if (pdf != null) {
                            try (PdfRenderer.Page sourcePage = pdf.openPage(filePages.get(index))) {
                                drawPdf(page.getCanvas(), current, sourcePage);
                            }
                        } else if (raster != null) {
                            drawRasterPage(page.getCanvas(), current, raster, filePages.get(index));
                        } else if (image != null) {
                            final RectF target = target(current, imageWidth * 72.0f / dpiX, imageHeight * 72.0f / dpiY);
                            clip(page.getCanvas(), current);
                            page.getCanvas().drawBitmap(image, null, target, new Paint(Paint.FILTER_BITMAP_FLAG));
                        } else {
                            throw new IllegalArgumentException("The source image could not be decoded");
                        }
                    } finally {
                        document.finishPage(page);
                    }
                    written.add(new PageRange(index, index));
                }
                if (!signal.isCanceled() && !stopped && current == finalLayout && !written.isEmpty()) document.writeTo(output);
                if (written.size() == count) return Collections.singletonList(PageRange.ALL_PAGES);
            } finally {
                document.close();
                if (image != null) image.recycle();
            }
            return written;
        }

        private Bitmap decodeImage(File file) {
            final BitmapFactory.Options options = new BitmapFactory.Options();
            options.inPreferredConfig = Bitmap.Config.ARGB_8888;
            int sample = 1;
            while (((imageWidth + sample - 1L) / sample) * ((imageHeight + sample - 1L) / sample) > 8_000_000) {
                sample *= 2;
            }
            options.inSampleSize = sample;
            try {
                return BitmapFactory.decodeFile(file.getPath(), options);
            } catch (OutOfMemoryError error) {
                throw new IllegalStateException("Insufficient memory to decode the print image", error);
            }
        }

        private void drawRasterPage(Canvas canvas, Layout layout, GeneratedPages raster, int index) throws IOException {
            final long offset = index == 0 ? 0 : raster.ends.get(index - 1).requireInt64();
            try (FileInputStream input = new FileInputStream(raster.file)) {
                input.getChannel().position(offset);
                try (BufferedInputStream stream = new BufferedInputStream(input)) {
                    final Bitmap bitmap = BitmapFactory.decodeStream(stream);
                    if (bitmap == null) throw new IOException("Could not decode a rendered print page");
                    try {
                        clip(canvas, layout);
                        canvas.drawBitmap(bitmap, null, new RectF(0, 0, layout.width, layout.height),
                                new Paint(Paint.FILTER_BITMAP_FLAG));
                    } finally {
                        bitmap.recycle();
                    }
                }
            }
        }

        private RectF printableArea(Layout layout) {
            final RectF area = new RectF(Math.max(layout.area.left, margins.left),
                    Math.max(layout.area.top, margins.top), Math.min(layout.area.right, layout.width - margins.right),
                    Math.min(layout.area.bottom, layout.height - margins.bottom));
            if (area.isEmpty()) throw new IllegalArgumentException("The page has no printable area");
            return area;
        }

        private RectF target(Layout current, float width, float height) {
            final RectF area = printableArea(current);
            final float scale = actual ? 1 : Math.min(area.width() / width, area.height() / height);
            final float x = area.centerX() - width * scale / 2;
            final float y = area.centerY() - height * scale / 2;
            return new RectF(x, y, x + width * scale, y + height * scale);
        }

        private void clip(Canvas canvas, Layout layout) {
            canvas.clipRect(printableArea(layout));
        }

        private void drawPdf(Canvas canvas, Layout layout, PdfRenderer.Page sourcePage) {
            final RectF target = target(layout, sourcePage.getWidth(), sourcePage.getHeight());
            final float density = Math.min(3, (float) Math.sqrt(8000000.0 / (target.width() * target.height())));
            final int width = Math.max(1, Math.round(target.width() * density));
            final int height = Math.max(1, Math.round(target.height() * density));
            final Bitmap bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            try {
                bitmap.eraseColor(Color.WHITE);
                final Matrix transform = new Matrix();
                transform.setScale(width / (float) sourcePage.getWidth(), height / (float) sourcePage.getHeight());
                sourcePage.render(bitmap, null, transform, PdfRenderer.Page.RENDER_MODE_FOR_PRINT);
                canvas.save();
                clip(canvas, layout);
                canvas.drawBitmap(bitmap, null, target, new Paint(Paint.FILTER_BITMAP_FLAG));
                canvas.restore();
            } finally {
                bitmap.recycle();
            }
        }
    }
}
