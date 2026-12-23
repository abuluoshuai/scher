// Big-doc scroll probe: reproduce the growing-private-bytes bug seen in
// the real app on an 18MB document, and identify which structure grows.
// ASCII only.
#include "d2d_init.h"
#include "editor.h"
#include "input.h"
#include "render.h"
#include "settings.h"
#include "tabs.h"
#include "search.h"
#include "overlays.h"

#include <windows.h>
#include <psapi.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <memory>

size_t privateMB() {
    PROCESS_MEMORY_COUNTERS mc{};
    mc.cb = sizeof mc;
    GetProcessMemoryInfo(GetCurrentProcess(), &mc, sizeof mc);
    return (size_t)mc.PagefileUsage / (1024 * 1024);
}

// The REAL frame path from main_d2d.cpp (linked into the test build with
// WinMain fenced off via TINTA_TEST_BUILD)
void render(App& app);

int runBigDocProbe() {
    auto state = std::make_unique<App>();
    App& app = *state;
    app.hwnd = CreateWindowExW(0, L"STATIC", L"big doc probe", WS_POPUP,
                               0, 0, 1050, 900, nullptr, nullptr, nullptr, nullptr);
    if (!app.hwnd || !initD2D(app) || !createRenderTarget(app)) {
        std::cerr << "renderer init failed\n";
        return 2;
    }
    // Swap to a HARDWARE render target like the real app's GPU warm-up does
    // (WM_APP_GPU_READY -> useHardwareRT=true -> createRenderTarget). This
    // is the one structural difference between the probe (stable) and the
    // real app (grows ~260MB per scroll cycle on a big document).
    {
        app.useHardwareRT = true;
        createRenderTarget(app);
    }
    app.width = 1050;
    app.height = 900;
    applyTheme(app, 0);
    updateTextFormats(app);
    app.fileWatchEnabled = false;

    // generate the big doc on the fly
    std::wstring dir;
    {
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        dir = std::wstring(tmp) + L"scher-bigdoc";
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    std::wstring docPath = dir + L"\\big.md";
    {
        const char* words[] = {"text","data","value","result","analysis",
                               "method","structure","content","section","detail"};
        std::string body;
        body.reserve(20u * 1024 * 1024);
        body += "# BIG DOCUMENT STRESS\n\n";
        char buf[512];
        for (int i = 0; i < 40000; i++) {
            if (i % 10 == 9) {
                snprintf(buf, sizeof buf, "## Section %d\n\n", i / 10);
                body += buf;
            }
            if (i % 50 == 49) {
                body += "```python\n";
                for (int j = 0; j < 20; j++) {
                    snprintf(buf, sizeof buf, "def func_%d(x): return x * %d + %d\n",
                             j, j, i);
                    body += buf;
                }
                body += "```\n\n";
            }
            snprintf(buf, sizeof buf, "Paragraph %d with ", i);
            body += buf;
            for (int w = 0; w < 60; w++)
                body += std::string(words[(i + w) % 10]) + " ";
            body += "\n\n";
        }
        HANDLE f = CreateFileW(docPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD written = 0;
        WriteFile(f, body.data(), (DWORD)body.size(), &written, nullptr);
        CloseHandle(f);
    }

    auto frame = [&]() {
        // The REAL WM_PAINT path: render() does the viewport-first layout,
        // the chunk post, the cull loop, DrawTextLayout for every visible
        // run, scrollbar, overlays, EndDraw — exactly what the message pump
        // runs 60 times a second while the wheel spins.
        render(app);
    };
    auto drain = [&]() {
        // The message loop keeps posting WM_APP_LAYOUT_CHUNK until done;
        // frames render between slices. The probe has no pump, so stand in
        // for the chunk handler directly: render like WM_PAINT would, then
        // run one 10ms slice the way WM_APP_LAYOUT_CHUNK does.
        while (!app.layoutComplete) {
            render(app);
            app.renderTarget->BeginDraw();
            layoutDocumentContinue(app, 10000);
            app.renderTarget->EndDraw();
        }
    };
    auto sizes = [&]() {
        std::cout << "  runs=" << app.layoutTextRuns.size()
                  << " rects=" << app.layoutRects.size()
                  << " lines=" << app.layoutLines.size()
                  << " buckets=" << app.lineBuckets.size()
                  << " textRects=" << app.textRects.size()
                  << " docText=" << app.docText.size() / 1024 << "KB"
                  << " anchors=" << app.scrollAnchors.size()
                  << " editorLineStarts=" << app.editorLineStarts.size()
                  << " codeBlocks=" << app.codeBlocks.size()
                  << " editorLineCache=" << app.editorLineLayoutCache.size()
                  << "\n";
    };

    openDocumentInViewer(app, docPath);
    frame();
    std::cout << "after open: " << privateMB() << "MB\n";
    sizes();

    for (int cycle = 1; cycle <= 8; cycle++) {
        // Fast flick like a real user: 60 wheel ticks, NO draining between
        // them — layout keeps getting interrupted and restarted from the
        // viewport each tick (this is the real app's behavior while the
        // wheel keeps spinning)
        for (int i = 0; i < 60; i++) {
            app.targetScrollY += 3000.0f;
            app.scrollY = app.targetScrollY;
            frame();
        }
        // pause at the bottom: the chunk posts continue until complete
        drain();
        // jump back to top
        app.scrollY = 0;
        app.targetScrollY = 0;
        frame();
        drain();
        std::cout << "cycle " << cycle << ": " << privateMB() << "MB\n";
    }
    sizes();
    std::cout << "hr=" << (app.useHardwareRT ? 1 : 0)
              << " rt=" << (void*)app.renderTarget
              << " drawCalls=" << app.drawCalls << "\n";
    std::cout << "\nbig-doc probe done\n";
    return 0;
}
