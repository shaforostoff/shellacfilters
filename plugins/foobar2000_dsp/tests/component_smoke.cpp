/* ========================================
 *  component_smoke
 *
 *  Loads the built foo_dsp_decrackle.dll the same way foobar2000 does -
 *  through foobar2000_get_interface() and the service factory list - then
 *  registers the DSP, instantiates it from a preset and pushes audio through
 *  it. Verifies the parts the pure-DSP harness cannot reach: service
 *  registration, preset round-tripping, dsp_v3 live reconfiguration, format
 *  changes and the dialog resource.
 *
 *  foobar2000 must be installed (for shared.dll) and must match this build's
 *  architecture. If it is not, the test reports SKIPPED and succeeds.
 *
 *    component_smoke <path-to-component.dll> [foobar2000-directory]
 *                    [--dialog <id>] [--slider <id>] [--label <id>]
 *                    [--editor <id>]
 *                    [--screenshot <out.bmp>]
 * ======================================== */

#include "stdafx_host.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

// Which resource ids to poke; the two components number theirs differently.
int g_dialogId = 101;
int g_sliderId = 1001;
int g_labelId  = 1011;
//! Non-zero for a component whose dialog is owner-drawn and so has no trackbar
//! to move. The probe types at that control instead - which is a stronger check
//! than moving a slider, since it goes through the same keyboard path a user
//! does rather than through a control the system implements.
int g_editorId = 0;

void check(bool ok, const char * what) {
    std::printf("  %-58s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) ++g_failures;
}

std::wstring findFoobarDir(const wchar_t * hint) {
    std::vector<std::wstring> candidates;
    if (hint && *hint) candidates.push_back(hint);
    const wchar_t * envNames[] = { L"FOOBAR2000_DIR", L"ProgramFiles", L"ProgramFiles(x86)" };
    for (size_t i = 0; i < 3; ++i) {
        wchar_t buf[MAX_PATH * 2];
        const DWORD n = GetEnvironmentVariableW(envNames[i], buf, (DWORD)(MAX_PATH * 2));
        if (n == 0 || n >= MAX_PATH * 2) continue;
        std::wstring p(buf);
        if (i != 0) p += L"\\foobar2000";
        candidates.push_back(p);
    }
    for (size_t i = 0; i < candidates.size(); ++i) {
        const std::wstring probe = candidates[i] + L"\\shared.dll";
        if (GetFileAttributesW(probe.c_str()) != INVALID_FILE_ATTRIBUTES) return candidates[i];
    }
    return std::wstring();
}

//! The playback DSP chain, for the View > DSP windows. Tells the component of
//! every change, as foobar2000 does.
class stub_chain : public dsp_config_manager {
public:
    void get_core_settings(dsp_chain_config & out) override { out.copy(s_chain); }
    void set_core_settings(const dsp_chain_config & in) override {
        s_chain.copy(in);
        for (size_t i = 0; i < s_watchers.size(); ++i)
            s_watchers[i]->on_core_settings_change(s_chain);
    }
    bool configure_popup(dsp_chain_config &, fb2k::hwnd_t, const char *) override { return false; }
    fb2k::hwnd_t configure_embedded(const dsp_chain_config &, fb2k::hwnd_t, unsigned, bool) override { return NULL; }
    void configure_embedded_retrieve(fb2k::hwnd_t, dsp_chain_config &) override {}
    void configure_embedded_change(fb2k::hwnd_t, const dsp_chain_config &) override {}

    static dsp_chain_config_impl s_chain;
    static std::vector<dsp_config_callback::ptr> s_watchers;
};
dsp_chain_config_impl stub_chain::s_chain;
std::vector<dsp_config_callback::ptr> stub_chain::s_watchers;

//! Minimal stand-in for the host. The DSP chain is the only service it has.
class stub_api : public foobar2000_api {
public:
    service_class_ref service_enum_find_class(const GUID & guid) override {
        return guid == dsp_config_manager::class_guid ? (service_class_ref)this : NULL;
    }
    bool service_enum_create(service_ptr_t<service_base> & out, service_class_ref which, t_size) override {
        if (which == NULL) return false;
        out = new service_impl_t<stub_chain>();
        return true;
    }
    t_size service_enum_get_count(service_class_ref which) override { return which != NULL ? 1 : 0; }
    fb2k::hwnd_t get_main_window() override { return NULL; }
    bool assert_main_thread() override { return true; }
    bool is_main_thread() override { return true; }
    bool is_shutting_down() override { return false; }
    const char * get_profile_path() override { return "file://."; }
    bool is_initializing() override { return false; }
    bool is_portable_mode_enabled() override { return true; }
    bool is_quiet_mode_enabled() override { return true; }
};

typedef foobar2000_client * (_cdecl * get_interface_t)(foobar2000_api *, HINSTANCE);

//! Fills a chunk with a quiet tone plus periodic clicks.
void fillChunk(audio_chunk & chunk, unsigned channels, unsigned rate,
               size_t frames, size_t phase) {
    chunk.set_sample_rate(rate);
    chunk.set_channels(channels, audio_chunk::g_guess_channel_config(channels));
    chunk.set_data_size(frames * channels);
    chunk.set_sample_count(frames);
    audio_sample * p = chunk.get_data();
    for (size_t n = 0; n < frames; ++n) {
        const size_t t = phase + n;
        double v = 0.2 * sin(6.2831853 * 440.0 * (double)t / (double)rate);
        if ((t % 1500) == 0) v += 0.75;
        for (unsigned c = 0; c < channels; ++c) {
            p[n * channels + c] = (audio_sample)(v * (c == 1 ? -1.0 : 1.0));
        }
    }
}

bool chunkIsFinite(const audio_chunk & chunk) {
    const audio_sample * p = chunk.get_data();
    const t_size n = chunk.get_used_size();
    for (t_size i = 0; i < n; ++i) {
        const double v = (double)p[i];
        if (!(v > -1.0e30 && v < 1.0e30)) return false;
    }
    return true;
}

double chunkPeak(const audio_chunk & chunk) {
    const audio_sample * p = chunk.get_data();
    const t_size n = chunk.get_used_size();
    double peak = 0.0;
    for (t_size i = 0; i < n; ++i) {
        const double v = fabs((double)p[i]);
        if (v > peak) peak = v;
    }
    return peak;
}

//! Runs `count` chunks of the given format through the DSP, the last of them
//! with `lastFlags` - dsp::FLUSH to end playback there.
bool pump(dsp::ptr d, unsigned channels, unsigned rate, size_t frames, size_t count,
          double * outPeak, int lastFlags = 0) {
    double peak = 0.0;
    for (size_t i = 0; i < count; ++i) {
        dsp_chunk_list_impl list;
        audio_chunk * c = list.add_item(frames * channels);
        fillChunk(*c, channels, rate, frames, i * frames);
        d->run_abortable(&list, dsp_track_t(), (i + 1 == count) ? lastFlags : 0, fb2k::noAbort);
        for (t_size k = 0; k < list.get_count(); ++k) {
            if (!chunkIsFinite(*list.get_item(k))) return false;
            const double p = chunkPeak(*list.get_item(k));
            if (p > peak) peak = p;
        }
    }
    if (outPeak) *outPeak = peak;
    return true;
}

//! Stereo 44.1 kHz chunks `first`..`first + count - 1`, as pump() makes them,
//! through the DSP. Adds the frames that come out to `outFrames`; with
//! `untouched`, also requires every chunk out to be the chunk that went in.
bool pumpCounted(dsp::ptr d, size_t frames, size_t first, size_t count,
                 size_t & outFrames, bool untouched, int lastFlags = 0) {
    for (size_t i = first; i < first + count; ++i) {
        dsp_chunk_list_impl list;
        audio_chunk * c = list.add_item(frames * 2);
        fillChunk(*c, 2, 44100, frames, i * frames);
        d->run_abortable(&list, dsp_track_t(), (i + 1 == first + count) ? lastFlags : 0,
                         fb2k::noAbort);
        if (untouched && list.get_count() != 1) return false;
        for (t_size k = 0; k < list.get_count(); ++k) {
            const audio_chunk * o = list.get_item(k);
            outFrames += o->get_sample_count();
            if (!untouched) continue;
            audio_chunk_impl want;
            fillChunk(want, 2, 44100, frames, i * frames);
            if (o->get_sample_count() != frames
                || memcmp(o->get_data(), want.get_data(), frames * 2 * sizeof(audio_sample)) != 0)
                return false;
        }
    }
    return true;
}

//! A stand-in for a track in a playlist. Declick and Dehum tell tracks apart by
//! the handle get_cur_file() gives them, and Dehum asks for its location; the
//! rest is never reached from a DSP.
class fake_track : public metadb_handle {
public:
    explicit fake_track(const char * path) : m_loc(path, 0) {}

    const playable_location & get_location() const override { return m_loc; }

    bool format_title(titleformat_hook *, pfc::string_base &, const service_ptr_t<titleformat_object> &,
                      titleformat_text_filter *) override { return false; }
    void metadb_lock() override {}
    void metadb_unlock() override {}
    t_filestats get_filestats() const override { return filestats_invalid; }
    bool is_info_loaded() const override { return false; }
    bool get_info(file_info &) const override { return false; }
    bool get_info_locked(const file_info * &) const override { return false; }
    bool is_info_loaded_async() const override { return false; }
    bool get_info_async(file_info &) const override { return false; }
    bool get_info_async_locked(const file_info * &) const override { return false; }
    void format_title_from_external_info(const file_info &, titleformat_hook *, pfc::string_base &,
                                         const service_ptr_t<titleformat_object> &,
                                         titleformat_text_filter *) override {}
    bool format_title_nonlocking(titleformat_hook *, pfc::string_base &, const service_ptr_t<titleformat_object> &,
                                 titleformat_text_filter *) override { return false; }
    void format_title_from_external_info_nonlocking(const file_info &, titleformat_hook *, pfc::string_base &,
                                                    const service_ptr_t<titleformat_object> &,
                                                    titleformat_text_filter *) override {}
    bool get_browse_info(file_info &, t_filetimestamp &) const override { return false; }
    bool get_browse_info_locked(const file_info * &, t_filetimestamp &) const override { return false; }
    bool get_info_ref(metadb_info_container::ptr &) const override { return false; }
    bool get_async_info_ref(metadb_info_container::ptr &) const override { return false; }
    void get_browse_info_ref(metadb_info_container::ptr &, metadb_info_container::ptr &) const override {}
    metadb_info_container::ptr get_info_ref() const override { return metadb_info_container::ptr(); }
    metadb_info_container::ptr get_async_info_ref() const override { return metadb_info_container::ptr(); }

private:
    playable_location_impl m_loc;
};

//! `count` stereo 44.1 kHz chunks of `frames` as one track, the last of them
//! with `lastFlags`. Adds the frames that come out to `outFrames` and the left
//! channel to `left`.
bool pumpTrack(dsp::ptr d, const metadb_handle_ptr & track, size_t frames, size_t count,
               int lastFlags, size_t & outFrames, std::vector<audio_sample> & left) {
    for (size_t i = 0; i < count; ++i) {
        dsp_chunk_list_impl list;
        audio_chunk * c = list.add_item(frames * 2);
        fillChunk(*c, 2, 44100, frames, i * frames);
        d->run_abortable(&list, track, (i + 1 == count) ? lastFlags : 0, fb2k::noAbort);
        for (t_size k = 0; k < list.get_count(); ++k) {
            const audio_chunk * o = list.get_item(k);
            if (o->get_channels() != 2 || !chunkIsFinite(*o)) return false;
            const t_size n = o->get_sample_count();
            const audio_sample * p = o->get_data();
            for (t_size f = 0; f < n; ++f) left.push_back(p[2 * f]);
            outFrames += n;
        }
    }
    return true;
}

//! The longest run of exact zeros in `x`. The test tone never holds still for
//! more than a sample, so a run is silence the DSP put there.
size_t longestZeroRun(const std::vector<audio_sample> & x) {
    size_t best = 0, run = 0;
    for (size_t i = 0; i < x.size(); ++i) {
        run = (x[i] == 0) ? run + 1 : 0;
        if (run > best) best = run;
    }
    return best;
}

// -- configuration dialog ----------------------------------------------------

//! Records what the dialog pushes back at the host.
class recording_callback : public dsp_preset_edit_callback {
public:
    void on_preset_changed(const dsp_preset & p) override {
        m_last = p;
        ++m_count;
    }
    dsp_preset_impl m_last;
    int             m_count = 0;
};

struct probe_args {
    DWORD mainThread;
    bool  accept;       // true: press OK, false: press Cancel
    bool  foundDialog;
    bool  foundSlider;
    bool  labelUpdated;
    bool  foundEditor;
    bool  greyed;       // Declick: Decrackle off greys the Hiss cut row
    bool  ungreyed;     // and back on makes it live again
    int   sliderPos;
    const wchar_t * screenshot;   // optional .bmp to write, for eyeballing the layout
};

//! Dumps a window to a 24 bit BMP. Only used by --screenshot.
void saveWindowBmp(HWND wnd, const wchar_t * path) {
    RECT rc;
    if (!GetWindowRect(wnd, &rc)) return;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    const HDC screen = GetDC(NULL);
    const HDC mem = CreateCompatibleDC(screen);
    const HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    const HGDIOBJ prev = SelectObject(mem, bmp);
    PrintWindow(wnd, mem, 0);

    BITMAPINFOHEADER bi = {};
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = -h;           // top-down
    bi.biPlanes = 1;
    bi.biBitCount = 24;
    bi.biCompression = BI_RGB;

    const int stride = ((w * 3) + 3) & ~3;
    std::vector<unsigned char> pixels((size_t)stride * (size_t)h);
    GetDIBits(mem, bmp, 0, h, &pixels[0], (BITMAPINFO *)&bi, DIB_RGB_COLORS);

    SelectObject(mem, prev);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);

    BITMAPFILEHEADER fh = {};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(bi);
    fh.bfSize = fh.bfOffBits + (DWORD)pixels.size();
    bi.biHeight = h;            // bottom-up for the file
    // Flip the rows now that the header says bottom-up.
    std::vector<unsigned char> flipped(pixels.size());
    for (int y = 0; y < h; ++y) {
        memcpy(&flipped[(size_t)(h - 1 - y) * stride], &pixels[(size_t)y * stride], stride);
    }

    FILE * f = NULL;
    if (_wfopen_s(&f, path, L"wb") != 0 || f == NULL) return;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&bi, sizeof(bi), 1, f);
    fwrite(&flipped[0], 1, flipped.size(), f);
    fclose(f);
}

BOOL CALLBACK findDialogProc(HWND wnd, LPARAM lp) {
    wchar_t cls[64];
    if (GetClassNameW(wnd, cls, 64) == 0) return TRUE;
    if (wcscmp(cls, L"#32770") != 0) return TRUE;      // the dialog window class
    if (!IsWindowVisible(wnd)) return TRUE;
    *(HWND *)lp = wnd;
    return FALSE;
}

DWORD WINAPI dialogProbe(LPVOID param) {
    probe_args * a = (probe_args *)param;

    HWND dlg = NULL;
    for (int i = 0; i < 200 && dlg == NULL; ++i) {   // up to 10 s
        EnumThreadWindows(a->mainThread, findDialogProc, (LPARAM)&dlg);
        if (dlg == NULL) Sleep(50);
    }
    if (dlg == NULL) return 0;
    a->foundDialog = true;

    if (g_editorId != 0) {
        const HWND editor = GetDlgItem(dlg, g_editorId);
        if (editor != NULL) {
            a->foundEditor = true;
            // Where the editor has a text field, put the focus in it first, as
            // the dialog itself may on being activated: a value set by other
            // means must survive the field losing the focus to OK. SetFocus
            // only works across threads with their input attached.
            const HWND field = FindWindowExW(editor, NULL, L"Edit", NULL);
            if (field != NULL
                && AttachThreadInput(GetCurrentThreadId(), a->mainThread, TRUE)) {
                SetFocus(field);
                AttachThreadInput(GetCurrentThreadId(), a->mainThread, FALSE);
            }
            // SendMessage rather than SetFocus: this runs on a different thread
            // from the dialog, where SetFocus does nothing, while SendMessage
            // marshals across and is handled on the dialog's own thread exactly
            // as a real key press would be.
            SendMessageW(editor, WM_KEYDOWN, VK_UP, 0);
            SendMessageW(editor, WM_KEYUP,   VK_UP, 0);
        }
    }

    const HWND slider = GetDlgItem(dlg, g_sliderId);
    if (g_editorId == 0 && slider != NULL) {
        a->foundSlider = true;
        // Drive the control the way the user would, then tell the dialog about
        // it exactly as the trackbar does.
        SendMessageW(slider, TBM_SETPOS, TRUE, (LPARAM)a->sliderPos);
        SendMessageW(dlg, WM_HSCROLL,
                     MAKEWPARAM(SB_THUMBPOSITION, a->sliderPos), (LPARAM)slider);

        wchar_t label[64] = { 0 };
        GetDlgItemTextW(dlg, g_labelId, label, 64);
        wchar_t expected[64];
        _snwprintf_s(expected, 64, _TRUNCATE, L"%.3f",
                     (double)a->sliderPos / 1000.0);
        a->labelUpdated = (wcscmp(label, expected) == 0);
    }

    // Declick's Decrackle box and Hiss cut row; the ids are in its resource.h.
    const HWND decrackle = GetDlgItem(dlg, 2050);
    const HWND hiss[] = { GetDlgItem(dlg, 2006), GetDlgItem(dlg, 2016), GetDlgItem(dlg, 2026) };
    if (decrackle != NULL && hiss[0] != NULL && hiss[1] != NULL && hiss[2] != NULL) {
        SendMessageW(decrackle, BM_CLICK, 0, 0);
        a->greyed = !IsWindowEnabled(hiss[0]) && !IsWindowEnabled(hiss[1]) && !IsWindowEnabled(hiss[2]);
        SendMessageW(decrackle, BM_CLICK, 0, 0);
        a->ungreyed = IsWindowEnabled(hiss[0]) && IsWindowEnabled(hiss[1]) && IsWindowEnabled(hiss[2]);
    }

    if (a->screenshot != NULL) {
        Sleep(250);   // let the theme engine finish painting
        saveWindowBmp(dlg, a->screenshot);
    }

    const int id = a->accept ? IDOK : IDCANCEL;
    PostMessageW(dlg, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)GetDlgItem(dlg, id));
    return 0;
}

//! Opens the config dialog, pokes a slider, then presses OK or Cancel.
bool driveDialog(dsp_entry::ptr entryService, const dsp_preset & start,
                 bool accept, int sliderPos, recording_callback & cb,
                 probe_args & probe, const wchar_t * screenshot = NULL) {
    dsp_entry_v2::ptr v2;
    if (!(v2 &= entryService)) return false;

    probe.mainThread   = GetCurrentThreadId();
    probe.accept       = accept;
    probe.foundDialog  = false;
    probe.foundSlider  = false;
    probe.labelUpdated = false;
    probe.sliderPos    = sliderPos;
    probe.screenshot   = screenshot;

    const HANDLE th = CreateThread(NULL, 0, dialogProbe, &probe, 0, NULL);
    if (th == NULL) return false;

    v2->show_config_popup_v2(start, NULL, cb);   // blocks until the probe closes it

    WaitForSingleObject(th, 15000);
    CloseHandle(th);
    return true;
}

} // anonymous namespace

int wmain(int argc, wchar_t ** argv) {
    if (argc < 2) {
        std::printf("usage: component_smoke <foo_dsp_decrackle.dll> [foobar2000-dir]\n");
        return 2;
    }
    const std::wstring dllPath = argv[1];
    std::wstring fb2kHint, screenshot;
    for (int i = 2; i < argc; ++i) {
        if (wcscmp(argv[i], L"--screenshot") == 0 && i + 1 < argc) {
            screenshot = argv[++i];
        } else if (wcscmp(argv[i], L"--dialog") == 0 && i + 1 < argc) {
            g_dialogId = _wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"--slider") == 0 && i + 1 < argc) {
            g_sliderId = _wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"--label") == 0 && i + 1 < argc) {
            g_labelId = _wtoi(argv[++i]);
        } else if (wcscmp(argv[i], L"--editor") == 0 && i + 1 < argc) {
            g_editorId = _wtoi(argv[++i]);
        } else if (fb2kHint.empty()) {
            fb2kHint = argv[i];
        }
    }
    const std::wstring fb2kDir = findFoobarDir(fb2kHint.empty() ? NULL : fb2kHint.c_str());

    if (fb2kDir.empty()) {
        std::printf("SKIPPED: no foobar2000 installation found (shared.dll is needed).\n");
        return 0;
    }
    std::printf("foobar2000 directory: %ls\n", fb2kDir.c_str());

    SetDllDirectoryW(fb2kDir.c_str());
    const HMODULE mod = LoadLibraryExW(dllPath.c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (mod == NULL) {
        const DWORD err = GetLastError();
        if (err == ERROR_BAD_EXE_FORMAT) {
            std::printf("SKIPPED: %ls does not match the installed foobar2000's architecture.\n",
                        dllPath.c_str());
            return 0;
        }
        std::printf("FAILED: LoadLibrary(%ls) -> error %lu\n", dllPath.c_str(), (unsigned long)err);
        return 1;
    }
    std::printf("loaded %ls\n\n", dllPath.c_str());

    static stub_api api;
    // Point this process's own copy of the SDK at the stub too.
    g_foobar2000_api = &api;

    const get_interface_t entry =
        (get_interface_t)GetProcAddress(mod, "foobar2000_get_interface");
    check(entry != NULL, "exports foobar2000_get_interface");
    if (entry == NULL) return 1;

    foobar2000_client * client = entry(&api, mod);
    check(client != NULL, "foobar2000_get_interface returns a client");
    if (client == NULL) return 1;

    check(client->get_version() == FOOBAR2000_TARGET_VERSION,
          "client reports the expected API level (80 = fb2k 1.5+)");

    check(FindResourceW(mod, MAKEINTRESOURCEW(g_dialogId), (LPCWSTR)RT_DIALOG) != NULL,
          "configuration dialog resource is present");

    // --- find our dsp_entry in the factory list -----------------------------
    dsp_entry::ptr entryService;
    size_t factoryCount = 0;
    for (service_factory_base * f = client->get_service_list(); f != NULL; f = f->__internal__next) {
        ++factoryCount;
        if (f->get_class_guid() != dsp_entry::class_guid) continue;
        service_ptr_t<service_base> svc;
        f->instance_create(svc);
        dsp_entry::ptr e;
        if (e &= svc) entryService = e;
    }
    std::printf("  (%u service factories registered)\n", (unsigned)factoryCount);
    check(entryService.is_valid(), "registers a dsp_entry service");
    if (!entryService.is_valid()) return 1;

    pfc::string8 name;
    entryService->get_name(name);
    std::printf("  DSP name: \"%s\"\n", name.get_ptr());
    check(name.length() > 0, "dsp_entry reports a name");
    check(entryService->have_config_popup(), "dsp_entry advertises a config popup");

    // Dehum's scout thread starts in initquit::on_init, as foobar2000 starts
    // it, so that every instance below registers with it and the track
    // changes post to it; on_quit stops it at the end. Only Dehum's: the
    // other components' start-up wants a real foobar2000 behind it.
    std::vector<initquit::ptr> started;
    if (std::strncmp(name.get_ptr(), "Dehum", 5) == 0) {
        for (service_factory_base * f = client->get_service_list(); f != NULL; f = f->__internal__next) {
            if (f->get_class_guid() != initquit::class_guid) continue;
            service_ptr_t<service_base> svc;
            f->instance_create(svc);
            initquit::ptr q;
            if (q &= svc) {
                q->on_init();
                started.push_back(q);
            }
        }
        check(!started.empty(), "Dehum: starts its scout thread at on_init");
    }

    const GUID dspGuid = entryService->get_guid();
    check(dspGuid != pfc::guid_null, "dsp_entry reports a non-null GUID");

    // --- default preset round trip -----------------------------------------
    dsp_preset_impl preset;
    check(entryService->get_default_preset(preset), "produces a default preset");
    check(preset.get_owner() == dspGuid, "default preset is owned by the DSP GUID");
    check(preset.get_data_size() > 0, "default preset carries data");

    dsp::ptr instance;
    check(entryService->instantiate(instance, preset), "instantiates from the default preset");
    if (!instance.is_valid()) return 1;

    // --- audio ---------------------------------------------------------------
    // Ended with dsp::FLUSH: Declick's warm start holds a track's first seven
    // seconds, and gives them back here if playback ends sooner.
    double peak = 0.0;
    check(pump(instance, 2, 44100, 1024, 40, &peak, dsp::FLUSH), "stereo 44.1 kHz output stays finite");
    check(peak > 0.01, "stereo 44.1 kHz output is not silence");
    std::printf("  (peak after processing: %.3f)\n", peak);

    check(pump(instance, 1, 44100, 1024, 10, NULL),  "handles a switch to mono mid-stream");
    check(pump(instance, 6, 48000, 512,  10, NULL),  "handles a switch to 5.1 at 48 kHz");
    check(pump(instance, 2, 192000, 4096, 5, NULL),  "handles a switch to stereo at 192 kHz");

    instance->flush();
    check(pump(instance, 2, 44100, 1024, 10, NULL),  "keeps working after flush()");

    const double latency = instance->get_latency();
    std::printf("  (reported latency: %.2f ms)\n", latency * 1000.0);
    check(latency >= 0.0 && latency < 1.0, "reports a sane latency");
    check(!instance->need_track_change_mark(), "does not request track change marks");

    // --- a gapless track change -----------------------------------------------
    // Declick and Dehum notice it through get_cur_file(), not through a track
    // mark. Declick then drains the first track - keeping back the zeros the
    // drain pushes through - resets, and warm-starts the second: every frame
    // must come out exactly once, with no silence where they join. Each track
    // is longer than Declick's seven-second warm start, so both hold, warm and
    // hand back.
    if (std::strncmp(name.get_ptr(), "Declick", 7) == 0
        || std::strncmp(name.get_ptr(), "Dehum", 5) == 0
        || std::strncmp(name.get_ptr(), "Deverb", 6) == 0) {
        instance->flush();
        const metadb_handle_ptr a = fb2k::service_new<fake_track>("file://smoke-a.flac");
        const metadb_handle_ptr b = fb2k::service_new<fake_track>("file://smoke-b.flac");
        const size_t frames = 1024, count = 400;   // 9.3 s each
        size_t out = 0;
        std::vector<audio_sample> left;
        left.reserve(2 * frames * count + 65536);
        const bool ran = pumpTrack(instance, a, frames, count, 0, out, left)
                      && pumpTrack(instance, b, frames, count, dsp::FLUSH, out, left);
        std::printf("  (two tracks: %zu frames in, %zu out, longest silence %zu samples)\n",
                    2 * frames * count, out, longestZeroRun(left));
        check(ran && out == 2 * frames * count, "a gapless track change: every frame out, once");
        check(ran && longestZeroRun(left) < 16, "... and no silence where the tracks join");
    }

    // --- dsp_v3 live reconfiguration ----------------------------------------
    // Same GUID, a different payload, in the component's own layout: one it
    // could not parse would fall back to its defaults and change nothing.
    const bool isDeclick = std::strncmp(name.get_ptr(), "Declick", 7) == 0;
    dsp_preset_impl altered;
    {
        dsp_preset_builder b;
        if (isDeclick) {
            // version 3: sensitivity, extent, max ms, depth, wet, passes,
            // order, delta. Order 64 against the default 128.
            b << (t_uint32)3;
            b << 0.7f << 0.3f << 8.0f << 0.5f << 0.5f;
            b << (t_uint32)1 << (t_uint32)64 << (t_uint32)0;
        } else if (std::strncmp(name.get_ptr(), "Dehum", 5) == 0) {
            // version 2: sensitivity, bandwidth, search to, frequency,
            // rumble, wet, harmonics, delta. Pinned to 60 Hz, half wet.
            b << (t_uint32)2;
            b << 0.4f << 2.0f << 400.0f << 60.0f << 0.0f << 0.5f;
            b << (t_uint32)3 << (t_uint32)0;
        } else {
            // DeCrackle's version 1: Surface off, half wet.
            b << (t_uint32)1;
            b << 0.25f << 0.80f << 0.30f << 0.0f << 0.5f;
        }
        b.finish(dspGuid, altered);
    }
    // Declick's latency counts what its warm start holds, which grows with
    // every chunk pumped; a flush empties the hold and leaves the pipeline's.
    if (isDeclick) instance->flush();
    const double latencyBefore = instance->get_latency();
    check(instance->apply_preset_(altered), "accepts a live preset change (dsp_v3)");
    check(pump(instance, 2, 44100, 1024, 10, NULL), "still finite after a live preset change");
    if (isDeclick) {
        instance->flush();
        check(instance->get_latency() < latencyBefore,
              "the live preset was read: order 64 has the shorter latency");
    }

    // --- Declick's Bypass, foobar2000's own ----------------------------------
    // The default preset with Bypass, its last field but one, set: Hiss cut
    // follows it.
    if (isDeclick) {
        dsp_preset_impl bypassed = preset;
        {
            pfc::array_t<t_uint8> data;
            data.set_size(preset.get_data_size());
            memcpy(data.get_ptr(), preset.get_data(), preset.get_data_size());
            const t_uint8 on[4] = { 1, 0, 0, 0 };
            memcpy(data.get_ptr() + data.get_size() - 8, on, 4);
            bypassed.set_data(data.get_ptr(), data.get_size());
        }
        dsp::ptr b;
        check(entryService->instantiate(b, bypassed), "instantiates with Bypass on");
        size_t out = 0;
        check(b.is_valid() && pumpCounted(b, 1024, 0, 20, out, true),
              "Bypass passes every chunk through untouched");
        check(b.is_valid() && b->get_latency() == 0.0, "and reports no latency");
        b.release();

        // Live: process, tick Bypass, untick it, end playback. Every frame
        // that went in comes out once, and while bypassed it is the input.
        dsp::ptr live;
        entryService->instantiate(live, preset);
        size_t in = 0;
        out = 0;
        bool ok = live.is_valid();
        ok = ok && pumpCounted(live, 1024, 0, 400, out, false);   // past the warm start
        in += 400 * 1024;
        check(ok && out > 0 && out < in, "processing, with the pipeline's latency held back");
        live->apply_preset_(bypassed);
        size_t tail = 0;
        {
            dsp_chunk_list_impl list;
            audio_chunk * c = list.add_item(1024 * 2);
            fillChunk(*c, 2, 44100, 1024, 400 * 1024);
            live->run_abortable(&list, dsp_track_t(), 0, fb2k::noAbort);
            for (t_size k = 0; k < list.get_count(); ++k) tail += list.get_item(k)->get_sample_count();
            in += 1024;
            out += tail;
            audio_chunk_impl want;
            fillChunk(want, 2, 44100, 1024, 400 * 1024);
            const audio_chunk * last = list.get_count() ? list.get_item(list.get_count() - 1) : NULL;
            check(last && last->get_sample_count() == 1024
                  && memcmp(last->get_data(), want.get_data(), 1024 * 2 * sizeof(audio_sample)) == 0,
                  "ticking Bypass passes the chunk through after the pipeline's tail");
        }
        check(out == in, "and nothing is lost or repeated");
        ok = pumpCounted(live, 1024, 401, 20, out, true);
        in += 20 * 1024;
        check(ok && live->get_latency() == 0.0, "bypassed, the input comes back untouched");
        live->apply_preset_(preset);
        ok = pumpCounted(live, 1024, 421, 40, out, false, dsp::FLUSH);
        in += 40 * 1024;
        std::printf("  (bypass cycle: %u frames in, %u out)\n", (unsigned)in, (unsigned)out);
        check(ok && out == in, "unticked, it processes again and ends with every frame out");
        live.release();
    }

    // --- Dehum's Bypass, foobar2000's own ------------------------------------
    // Zero latency and in place, so the cycle is simpler: every chunk comes
    // back as one chunk, and while bypassed it is the input.
    if (std::strncmp(name.get_ptr(), "Dehum", 5) == 0) {
        dsp_preset_impl bypassed = preset;
        {
            pfc::array_t<t_uint8> data;
            data.set_size(preset.get_data_size());
            memcpy(data.get_ptr(), preset.get_data(), preset.get_data_size());
            const t_uint8 on[4] = { 1, 0, 0, 0 };
            memcpy(data.get_ptr() + data.get_size() - 4, on, 4);
            bypassed.set_data(data.get_ptr(), data.get_size());
        }
        dsp::ptr b;
        check(entryService->instantiate(b, bypassed), "instantiates with Bypass on");
        size_t out = 0;
        check(b.is_valid() && pumpCounted(b, 1024, 0, 20, out, true),
              "Bypass passes every chunk through untouched");
        b.release();

        dsp::ptr live;
        entryService->instantiate(live, preset);
        out = 0;
        bool ok = live.is_valid() && pumpCounted(live, 1024, 0, 40, out, false);
        size_t changed = 0;
        {
            // Processing: the default Rumble high-pass moves every chunk.
            dsp_chunk_list_impl list;
            audio_chunk * c = list.add_item(1024 * 2);
            fillChunk(*c, 2, 44100, 1024, 40 * 1024);
            live->run_abortable(&list, dsp_track_t(), 0, fb2k::noAbort);
            audio_chunk_impl want;
            fillChunk(want, 2, 44100, 1024, 40 * 1024);
            if (list.get_count() == 1
                && memcmp(list.get_item(0)->get_data(), want.get_data(),
                          1024 * 2 * sizeof(audio_sample)) != 0) changed = 1;
        }
        check(ok && changed == 1, "processing, the chunk is changed");
        live->apply_preset_(bypassed);
        check(pumpCounted(live, 1024, 41, 20, out, true), "ticked, the input comes back untouched");
        live->apply_preset_(preset);
        out = 0;
        ok = pumpCounted(live, 1024, 61, 20, out, false);
        check(ok && out == 20 * 1024, "unticked, it processes again, a chunk for a chunk");
        live.release();
    }

    // --- robustness against a corrupt stored preset -------------------------
    dsp_preset_impl corrupt;
    corrupt.set_owner(dspGuid);
    const unsigned char junk[3] = { 0xFF, 0x00, 0x7F };
    corrupt.set_data(junk, sizeof(junk));
    dsp::ptr fromCorrupt;
    check(entryService->instantiate(fromCorrupt, corrupt), "instantiates from a truncated preset");
    check(fromCorrupt.is_valid() && pump(fromCorrupt, 2, 44100, 1024, 5, NULL),
          "a truncated preset falls back to something that works");

    dsp_preset_impl empty;
    empty.set_owner(dspGuid);
    empty.set_data(NULL, 0);
    dsp::ptr fromEmpty;
    check(entryService->instantiate(fromEmpty, empty), "instantiates from an empty preset");
    check(fromEmpty.is_valid() && pump(fromEmpty, 2, 44100, 1024, 5, NULL),
          "an empty preset falls back to something that works");

    // --- configuration dialog ------------------------------------------------
    {
        recording_callback cb;
        probe_args probe = {};
        const bool ran = driveDialog(entryService, preset, true, 250, cb, probe,
                                     screenshot.empty() ? NULL : screenshot.c_str());
        if (!screenshot.empty()) std::printf("  wrote %ls\n", screenshot.c_str());
        check(ran, "dsp_entry_v2::show_config_popup_v2 is available");
        check(probe.foundDialog, "config dialog opens");
        if (g_editorId != 0) {
            check(probe.foundEditor, "config dialog hosts its editor control");
            check(cb.m_count > 0, "a key press pushes a live preset update");
            check(cb.m_count > 0 && !(cb.m_last == preset),
                  "and the preset it pushes differs from the one it started with");
        } else {
            check(probe.foundSlider, "config dialog has the Filter slider");
            check(probe.labelUpdated, "moving a slider refreshes its value label");
            check(cb.m_count > 0, "moving a slider pushes a live preset update");
        }
        if (wcsstr(dllPath.c_str(), L"foo_dsp_declick.dll") != NULL) {
            check(probe.greyed, "Decrackle off greys the Hiss cut row");
            check(probe.ungreyed, "and Decrackle on makes it live again");
        }
        if (cb.m_count > 0) {
            dsp::ptr fromDialog;
            check(entryService->instantiate(fromDialog, cb.m_last),
                  "the preset the dialog produced is instantiable");
            check(fromDialog.is_valid() && pump(fromDialog, 2, 44100, 1024, 5, NULL),
                  "the preset the dialog produced processes audio");
            fromDialog.release();
        }
    }
    {
        // Cancel has to hand the caller back exactly what it was given.
        recording_callback cb;
        probe_args probe = {};
        driveDialog(entryService, preset, false, 800, cb, probe);
        check(probe.foundDialog, "config dialog opens a second time");
        check(cb.m_count > 0 && cb.m_last == preset,
              "Cancel restores the preset the dialog started with");
    }

    // --- View > DSP window ---------------------------------------------------
    // Everything happens on this thread: the window is not modal.
    if (wcsstr(dllPath.c_str(), L"foo_dsp_declick.dll") != NULL
        || wcsstr(dllPath.c_str(), L"foo_dsp_dehum.dll") != NULL
        || wcsstr(dllPath.c_str(), L"foo_dsp_deverb.dll") != NULL) {
        mainmenu_commands::ptr menu;
        for (service_factory_base * f = client->get_service_list(); f != NULL; f = f->__internal__next) {
            service_ptr_t<service_base> svc;
            if (f->get_class_guid() == mainmenu_commands::class_guid) {
                f->instance_create(svc);
                menu &= svc;
            } else if (f->get_class_guid() == dsp_config_callback::class_guid) {
                f->instance_create(svc);
                dsp_config_callback::ptr w;
                if (w &= svc) stub_chain::s_watchers.push_back(w);
            }
        }
        check(menu.is_valid() && menu->get_parent() == mainmenu_groups::view_dsp,
              "registers a command in View > DSP");
        if (menu.is_valid()) {
            dsp_chain_config_impl & chain = stub_chain::s_chain;
            const auto open = [&]() -> HWND {
                menu->execute(0, NULL);
                HWND dlg = NULL;
                EnumThreadWindows(GetCurrentThreadId(), findDialogProc, (LPARAM)&dlg);
                return dlg;
            };
            const auto press = [](HWND dlg, int id) {
                SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)GetDlgItem(dlg, id));
            };
            const auto move = [](HWND dlg, int pos) {
                const HWND slider = GetDlgItem(dlg, g_sliderId);
                SendMessageW(slider, TBM_SETPOS, TRUE, (LPARAM)pos);
                SendMessageW(dlg, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, pos), (LPARAM)slider);
            };
            // Another DSP in the chain, which every step has to leave alone.
            dsp_preset_impl other;
            other.set_owner(mainmenu_groups::view_dsp);
            chain.add_item(other);

            HWND dlg = open();
            check(dlg != NULL, "the command opens the window");
            check(open() == dlg, "a second time, it is the same window");
            check(chain.get_count() == 1, "opening it leaves the chain alone");
            move(dlg, 250);
            check(chain.get_count() == 2 && chain.get_item(0).get_owner() == dspGuid,
                  "moving a slider puts the DSP first in the chain");
            press(dlg, IDCANCEL);
            check(!IsWindow(dlg) && chain.get_count() == 1, "Cancel takes it out again");

            dlg = open();
            press(dlg, IDOK);
            check(!IsWindow(dlg) && chain.get_count() == 2 && chain.get_item(0) == preset,
                  "OK adds it with the defaults");

            dlg = open();
            move(dlg, 250);
            const dsp_preset_impl moved = chain.get_item(0);
            check(chain.get_count() == 2 && moved != preset, "an edit replaces the chain's preset");
            press(dlg, IDCANCEL);
            check(chain.get_count() == 2 && chain.get_item(0) == preset, "Cancel puts the preset back");

            dlg = open();
            move(dlg, 800);
            dsp_config_manager::get()->core_enable_dsp(moved);
            check(SendDlgItemMessageW(dlg, g_sliderId, TBM_GETPOS, 0, 0) == 250,
                  "a change made elsewhere shows in the window");
            SendMessageW(dlg, WM_CLOSE, 0, 0);
            check(!IsWindow(dlg) && chain.get_item(0) == moved, "and closing keeps that change");

            dlg = open();
            move(dlg, 800);
            dsp_config_manager::get()->core_disable_dsp(dspGuid);
            press(dlg, IDCANCEL);
            check(chain.get_count() == 1, "taken out elsewhere, Cancel leaves it out");
            check(chain.get_item(0) == other, "the other DSP was left alone");
        }
        stub_chain::s_watchers.clear();
    }

    // Release everything before the module goes away.
    instance.release();
    fromCorrupt.release();
    fromEmpty.release();
    entryService.release();

    // The scout thread has had every track change above posted to it. Stopping
    // it must not take anything like on_quit's 5 s allowance.
    if (!started.empty()) {
        const ULONGLONG t0 = GetTickCount64();
        for (size_t i = 0; i < started.size(); ++i) started[i]->on_quit();
        const ULONGLONG ms = GetTickCount64() - t0;
        std::printf("  (scout thread stopped in %llu ms)\n", ms);
        check(ms < 1000, "Dehum: on_quit stops the scout thread at once");
        started.clear();
    }
    client->services_init(false);

    if (g_failures == 0) {
        std::printf("\nAll component checks passed.\n");
        return 0;
    }
    std::printf("\n%d component check(s) FAILED.\n", g_failures);
    return 1;
}
