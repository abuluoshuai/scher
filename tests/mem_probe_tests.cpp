// Memory-leak probe: drives the real App + D2D renderer through repeated
// interaction cycles, returning to a fixed baseline state between rounds,
// and reports private-bytes after each category. A category whose private
// bytes grows across rounds is the leak.
#include "d2d_init.h"
#include "editor.h"
#include "input.h"
#include "print.h"
#include "render.h"
#include "settings.h"
#include "tabs.h"
#include "search.h"
#include "overlays.h"
#include "annotations.h"

#include <windows.h>
#include <psapi.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shlwapi.lib")

namespace {

// render() lives in main_d2d.cpp which the test build excludes; a manual
// Begin/End pair over the same layout functions draws equivalently for
// memory purposes
static void frame(App& app) {
    app.renderTarget->BeginDraw();
    if (app.layoutDirty) {
        if (app.editMode) layoutDocumentViewportFirst(app);
        else layoutDocument(app);
        app.layoutDirty = false;
    }
    ensureLayoutComplete(app);
    app.renderTarget->EndDraw();
}

size_t privateMB() {
    // PrivateBytes = PageFileUsage x page size; matches Task Manager's
    // "Commit size" and the external monitor's Private column
    PROCESS_MEMORY_COUNTERS mc{};
    mc.cb = sizeof mc;
    GetProcessMemoryInfo(GetCurrentProcess(), &mc, sizeof mc);
    return (size_t)mc.PagefileUsage / (1024 * 1024);
}

size_t g_checks = 0;
void report(const char* tag, size_t before, size_t after, size_t rounds) {
    ++g_checks;
    long long delta = (long long)after - (long long)before;
    std::cout << tag << ": " << rounds << " rounds  " << before << "MB -> "
              << after << "MB  (delta " << delta << "MB)"
              << (delta > 8 ? "  <<< GROWING" : "") << '\n';
    std::cout.flush();
}

struct Modifiers { bool ctrl = false, shift = false, alt = false; };
void key(App& app, unsigned vk, Modifiers mods = {}) {
    BYTE original[256], pressed[256];
    GetKeyboardState(original);
    memcpy(pressed, original, sizeof pressed);
    pressed[VK_CONTROL] = mods.ctrl ? 0x80 : 0;
    pressed[VK_SHIFT] = mods.shift ? 0x80 : 0;
    pressed[VK_MENU] = mods.alt ? 0x80 : 0;
    SetKeyboardState(pressed);
    handleKeyDown(app, app.hwnd, vk);
    SetKeyboardState(original);
}

std::string readFixture(const wchar_t* path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// A document with inline code spans, links, math and a table — the paths
// a long reading session touches most
const char* kProbeDoc =
    "# Probe Document\n\n"
    "Paragraph with `inline code` and a [link](https://example.com) plus "
    "$x^2 + y_1$ math and ==highlight== and ^sup^ ~sub~ text.\n\n"
    "| Col A | Col B | Col C |\n"
    "|-------|-------|-------|\n"
    "| one   | two   | three |\n"
    "| four  | five  | six   |\n\n"
    "- list item one\n- list item two\n- list item three\n\n"
    "> quote line\n> more quote\n\n"
    "```cpp\nint main() { return 0; }\n```\n\n"
    "Second paragraph with more text to wrap across several lines when the "
    "column is narrow enough, forcing word-by-word measurement each layout.\n\n"
    "## Section Two\n\n"
    "Final paragraph anchors the bottom of the document.\n";

}  // namespace

int runMemProbeTests() {
    auto state = std::make_unique<App>();
    App& app = *state;
    app.hwnd = CreateWindowExW(0, L"STATIC", L"Scher mem probe", WS_POPUP,
                               0, 0, 1050, 900, nullptr, nullptr, nullptr, nullptr);
    if (!app.hwnd || !initD2D(app) || !createRenderTarget(app)) {
        std::cerr << "renderer init failed\n";
        return 2;
    }
    app.width = 1050;
    app.height = 900;
    updateTextFormats(app);
    Settings settings;
    settings.keyProfile = "windows";
    applyKeymap(app, settings);
    app.fileWatchEnabled = false;  // no external interference during probing

    // Fixed initial state: viewer mode on the probe document, scrolled to top
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"scher-mem-probe";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring docPath = dir + L"\\probe.md";
    {
        HANDLE f = CreateFileW(docPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD written = 0;
        WriteFile(f, kProbeDoc, (DWORD)strlen(kProbeDoc), &written, nullptr);
        CloseHandle(f);
    }
    openDocumentInViewer(app, docPath);

    auto backToBaseline = [&]() {
        // Close search, panels, overlays; viewer mode; scroll to top
        app.showSearch = false;
        app.searchActive = false;
        app.showToc = false;
        app.showFolderBrowser = false;
        app.showHelp = app.showSettings = false;
        app.showThemeChooser = false;
        app.hoveredLink.clear();
        if (app.editMode) {
            key(app, VK_ESCAPE);
        }
        app.scrollY = 0;
        app.targetScrollY = 0;
        app.layoutDirty = true;
        frame(app);
    };

    std::cout << "baseline after open: " << privateMB() << "MB\n\n";

    // --- Category 1: full relayout cycles (scroll through doc and back) ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 200; round++) {
            // scroll to bottom in steps, then jump back to top
            for (int i = 0; i < 20; i++) {
                app.targetScrollY += 60.0f;
                app.scrollY = app.targetScrollY;
                frame(app);
            }
            // ensureLayoutComplete forces the chunked layout to finish
            ensureLayoutComplete(app);
            app.scrollY = 0;
            app.targetScrollY = 0;
            frame(app);
        }
        report("scroll-relayout", before, privateMB(), 200);
    }

    // --- Category 2: search open/query/jump/close cycles ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 100; round++) {
            app.showSearch = true;
            app.searchActive = true;
            app.searchQuery = L"paragraph";
            performSearch(app);
            for (int jump = 0; jump < 3; jump++) {
                if (!app.searchMatches.empty()) {
                    app.searchCurrentIndex =
                        (app.searchCurrentIndex + 1) % (int)app.searchMatches.size();
                }
            }
            frame(app);
            // close and clear
            app.searchQuery.clear();
            app.searchMatches.clear();
            app.showSearch = false;
            app.searchActive = false;
            backToBaseline();
        }
        report("search-cycles", before, privateMB(), 100);
    }

    // --- Category 3: TOC panel open/close + filter cycles ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 100; round++) {
            app.showToc = true;
            app.tocAnimation = 1.0f;
            app.tocFilter = L"se";
            frame(app);
            app.tocFilter.clear();
            app.showToc = false;
            backToBaseline();
        }
        report("toc-cycles", before, privateMB(), 100);
    }

    // --- Category 4: edit mode enter/type/exit cycles ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 60; round++) {
            enterEditMode(app);
            // type a paragraph
            for (wchar_t ch : L"The quick brown fox jumps over the lazy dog. ")
                handleCharInput(app, app.hwnd, ch);
            editorMarkDirtyAndReparse(app);
            frame(app);
            // undo the typed text, then exit to viewer
            key(app, 'Z', {true});
            key(app, 'Z', {true});
            key(app, VK_ESCAPE);
            backToBaseline();
        }
        report("edit-cycles", before, privateMB(), 60);
    }

    // --- Category 5: theme/DPI-style format rebuilds (zoom apply) ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 50; round++) {
            app.zoomFactor = 1.25f;
            updateTextFormats(app);
            app.layoutDirty = true;
            frame(app);
            app.zoomFactor = 1.0f;
            updateTextFormats(app);
            app.layoutDirty = true;
            frame(app);
        }
        report("zoom-rebuilds", before, privateMB(), 50);
    }

    // --- Category 6: link hover / file-ref resolution cycles ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 300; round++) {
            app.hoveredLink = "https://example.com/very/long/url/path";
            handleMouseMove(app, app.hwnd,
                            MAKELPARAM(200 + (round % 100), 300 + (round % 200)));
            app.hoveredLink.clear();
            frame(app);
        }
        report("hover-cycles", before, privateMB(), 300);
    }

    // --- Category 7: annotations parse + render cycles ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 100; round++) {
            app.sourceText = "<!-- \"anchor phrase\" a note about it -->\n";
            annotationsParseSource(app);
            frame(app);
            app.annotations.clear();
            app.sourceText.clear();
        }
        report("annotation-cycles", before, privateMB(), 100);
    }

    // --- Category 8: document switch cycles (the real 48h session kept
    // switching between documents; each switch re-parses, re-lays-out and
    // swaps the image cache) ---
    {
        backToBaseline();
        // A second document to bounce against
        std::wstring doc2Path = dir + L"\\probe2.md";
        {
            HANDLE f = CreateFileW(doc2Path.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD written = 0;
            WriteFile(f, kProbeDoc, (DWORD)strlen(kProbeDoc), &written, nullptr);
            CloseHandle(f);
        }
        size_t before = privateMB();
        for (int round = 0; round < 40; round++) {
            openDocumentInViewer(app, doc2Path);
            frame(app);
            openDocumentInViewer(app, docPath);
            frame(app);
        }
        report("doc-switch", before, privateMB(), 40);
    }

    // --- Category 9: image cache churn — generate PNGs bigger than the
    // 64MB budget and cycle documents so entries get created/evicted ---
    {
        backToBaseline();
        // Build 4 PNGs of ~16MP decoded size (64MB each decoded): cycling
        // two docs with 2 images each forces constant LRU eviction
        std::wstring imgDir = dir + L"\\imgs";
        CreateDirectoryW(imgDir.c_str(), nullptr);
        // Generate via WIC directly — the test binary already links windowscodecs
        {
            CoInitialize(nullptr);
            std::wstring p = imgDir + L"\\big0.png";
            IWICImagingFactory* wic = nullptr;
            HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            if (SUCCEEDED(hr) && wic) {
                IWICBitmap* bmp = nullptr;
                if (SUCCEEDED(wic->CreateBitmap(3000, 3000,
                        GUID_WICPixelFormat24bppRGB, WICBitmapCacheOnDemand,
                        &bmp)) && bmp) {
                    // fill with a gradient so PNG compresses poorly
                    IWICBitmapLock* lock = nullptr;
                    UINT stride = 0;
                    if (SUCCEEDED(bmp->Lock(nullptr, WICBitmapLockWrite, &lock)) &&
                        lock) {
                        BYTE* bits = nullptr;
                        UINT size = 0;
                        if (SUCCEEDED(lock->GetStride(&stride)) &&
                            SUCCEEDED(lock->GetDataPointer(&size, &bits)) && bits) {
                            for (UINT y = 0; y < 3000; y++)
                                memset(bits + (size_t)y * stride, (y * 7) & 0xFF,
                                       (size_t)stride);
                        }
                        lock->Release();
                    }
                    IWICBitmapEncoder* enc = nullptr;
                    if (SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng,
                            nullptr, &enc)) && enc) {
                        IStream* stream = nullptr;
                        if (SUCCEEDED(SHCreateStreamOnFileEx(p.c_str(),
                                STGM_WRITE | STGM_CREATE, FILE_ATTRIBUTE_NORMAL,
                                0, nullptr, &stream)) && stream) {
                            if (SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache))) {
                                IWICBitmapFrameEncode* frameEnc = nullptr;
                                if (SUCCEEDED(enc->CreateNewFrame(&frameEnc, nullptr)) &&
                                    frameEnc) {
                                    frameEnc->Initialize(nullptr);
                                    frameEnc->SetSize(3000, 3000);
                                    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppRGB;
                                    frameEnc->SetPixelFormat(&fmt);
                                    frameEnc->WriteSource(bmp, nullptr);
                                    frameEnc->Commit();
                                }
                                enc->Commit();
                            }
                            stream->Release();
                        }
                        enc->Release();
                    }
                    bmp->Release();
                }
                wic->Release();
            }
        }
        // Document A references a real repo image (the WIC decoder rejected
        // the synthetic gradient PNG inside the message-window test host).
        // k_300308.png decodes to ~6MB; 6 copies of the reference (distinct
        // keys) cycle ~36MB in and out of the 64MB-bounded cache per switch.
        std::wstring bigSrc;
        for (const wchar_t* candidate : {
                 L"E:\\WorkBuddy\\量化选股\\images\\png\\k_300308.png",
                 L"E:\\WorkBuddy\\翠花工具包\\Markdown阅读器\\tests\\fixtures\\tab-hover-card\\shot.png"}) {
            if (GetFileAttributesW(candidate) != INVALID_FILE_ATTRIBUTES) {
                bigSrc = candidate;
                break;
            }
        }
        if (bigSrc.empty()) {
            std::cout << "image-churn skipped: no source image\n";
        } else {
            // copy 8 distinct-name variants so each round can reference a
            // growing set of keys — the true 48h scenario accumulates new
            // cache keys across many different documents
            for (int i = 0; i < 8; i++) {
                std::wstring to = dir + L"\\img" + std::to_wstring(i) + L".png";
                CopyFileW(bigSrc.c_str(), to.c_str(), FALSE);
            }
            std::wstring docA = dir + L"\\docA.md";
            HANDLE f = CreateFileW(docA.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD written = 0;
            CloseHandle(f);
            backToBaseline();
            size_t before = privateMB();
            size_t cachePeak = 0;
            std::string bodyBase =
                "# Image Doc R\n\n![a](img0.png)\n\n![b](img1.png)\n\n"
                "![c](img2.png)\n\n![d](img3.png)\n\nSome text.\n";
            for (int round = 0; round < 60; round++) {
                // each round rewrites the doc to reference a rotating set of
                // images, forcing the LRU to admit/evict across rounds
                std::string body = "# Image Doc R" + std::to_string(round) +
                                   "\n\n![a](img" + std::to_string(round % 8) +
                                   ".png)\n\n![b](img" +
                                   std::to_string((round + 1) % 8) +
                                   ".png)\n\n![c](img" +
                                   std::to_string((round + 2) % 8) +
                                   ".png)\n\n![d](img" +
                                   std::to_string((round + 3) % 8) +
                                   ".png)\n\nSome text.\n";
                f = CreateFileW(docA.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                WriteFile(f, body.c_str(), (DWORD)body.size(), &written, nullptr);
                CloseHandle(f);
                // bump the write time so the content genuinely differs per
                // round (avoids any same-doc shortcut)
                openDocumentInViewer(app, docA);
                ensureLayoutComplete(app);
                frame(app);
                cachePeak = std::max(cachePeak, app.imageCacheBytes);
                openDocumentInViewer(app, docPath);
                frame(app);
                if (round % 20 == 19) {
                    std::cout << "  round " << round + 1 << ": private="
                              << privateMB() << "MB cacheEntries="
                              << app.imageCache.size()
                              << " cacheBytes=" << app.imageCacheBytes / (1024 * 1024)
                              << "MB\n";
                }
            }
            std::cout << "  imageCache peak: " << cachePeak / (1024 * 1024)
                      << "MB, entries: " << app.imageCache.size()
                      << ", bytes now: " << app.imageCacheBytes / (1024 * 1024) << "MB\n";
            report("image-churn", before, privateMB(), 60);
        }
    }

    backToBaseline();

    // --- Category 10: link peek cycles — renderPeekBitmap parses another
    // document, swaps app.root, enters/exits print layout (two
    // updateTextFormats per peek), renders an offscreen 2x bitmap. This is
    // the real app's hover-preview path the earlier probe missed. ---
    {
        backToBaseline();
        // The peek target: a distinct document with enough content to
        // make the swap + relayout meaningful
        std::wstring peekPath = dir + L"\\peektarget.md";
        {
            std::string body;
            for (int s = 0; s < 30; s++) {
                body += "## Peek section\n\nParagraph with `code`, $m^2$ "
                        "math, | a | b | table rows and wrapping text to "
                        "fill several lines each layout.\n\n";
            }
            HANDLE f = CreateFileW(peekPath.c_str(), GENERIC_WRITE, 0,
                                   nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD written = 0;
            WriteFile(f, body.c_str(), (DWORD)body.size(), &written, nullptr);
            CloseHandle(f);
        }
        size_t before = privateMB();
        float h = 300.0f;
        for (int round = 0; round < 100; round++) {
            ID2D1Bitmap* bmp = renderPeekBitmap(app, peekPath, 400.0f, h);
            if (bmp) bmp->Release();
            frame(app);
        }
        report("link-peek", before, privateMB(), 100);
    }

    // --- Category 11: print preview open/browse/close cycles — full
    // pagination + per-page rasterization into app.printPreviewPixels ---
    {
        backToBaseline();
        size_t before = privateMB();
        for (int round = 0; round < 30; round++) {
            openPrintPreview(app, app.hwnd);
            frame(app);
            // flip through a few pages to force re-rasterization
            for (int p = 0; p < 3; p++) {
                printPreviewSetPage(app, app.printPreviewPage + 1);
                frame(app);
            }
            closePrintPreview(app, app.hwnd);
            backToBaseline();
        }
        report("print-preview", before, privateMB(), 30);
    }

    // --- Category 12: theme switch cycles — the heaviest format rebuild
    // (updateTextFormats + full palette swap + relayout), the real app's
    // theme chooser hover path does this per card ---
    {
        backToBaseline();
        size_t before = privateMB();
        int themes = 2;
        for (int round = 0; round < 40; round++) {
            applyTheme(app, round % themes);
            app.layoutDirty = true;
            frame(app);
            applyTheme(app, (round + 1) % themes);
            app.layoutDirty = true;
            frame(app);
        }
        report("theme-cycles", before, privateMB(), 40);
    }

    backToBaseline();
    std::cout << "\nmem-probe done: " << g_checks << " categories, growth flagged above\n";
    return 0;
}
