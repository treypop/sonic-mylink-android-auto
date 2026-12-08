// RadioRestore.exe - copy a backup tree from the thumb drive back onto the radio.
//
// Windows CE 6.0 / MIPSII, built with the same toolchain as vncview.exe.
//
// Source:      \MD\car radio dump      (the thumb drive mounts as \MD)
// Destination: "\"                     (so "...\car radio dump\Storage Card\..."
//                                       lands in "\Storage Card\...")
//
// Deliberately skipped:
//   - NK.bin / *.nb0        the OS image: writing it over a running unit is how
//                           you turn a bad flash into a brick
//   - anything that would  write onto \MD (the thumb drive itself)
//
// Files that are in use are renamed to <name>.old and replaced, so the restored
// copy is picked up on the next boot; if that path also fails the original is
// moved back. Every failure is logged with its Win32 error.
//
// A full log goes to \MD\radio_restore.log (always writable) and a condensed
// view is shown in the window.

#include <windows.h>
#include <tchar.h>
#include <string.h>
#include <stdio.h>

#define IDC_INFO    1001
#define IDC_LOG     1002
#define IDC_GO      1003
#define IDC_QUIT    1004
#define IDC_STATUS  1005

#define WM_APPEND   (WM_APP + 1)
#define WM_DONE     (WM_APP + 2)

static HWND   g_hwnd = NULL;
static HWND   g_log = NULL;
static HWND   g_go = NULL;
static HWND   g_status = NULL;
static HANDLE g_thread = NULL;
static HANDLE g_logfile = INVALID_HANDLE_VALUE;
static LONG g_stop = 0;
static int    g_files, g_failed, g_locked, g_dirs, g_skipped;
static BOOL   g_running = FALSE;

static TCHAR  g_src[MAX_PATH];
static TCHAR  g_dst[MAX_PATH] = _T("\\");

// ---------------------------------------------------------------------------
// logging

static void WriteLog(const TCHAR *s)
{
    if (g_logfile == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(g_logfile, s, lstrlen(s) * sizeof(TCHAR), &w, NULL);
    WriteFile(g_logfile, _T("\r\n"), 2 * sizeof(TCHAR), &w, NULL);
    FlushFileBuffers(g_logfile);
}

// wvsprintf only supports the plain conversions, no width/precision.
static void PostLog(const TCHAR *fmt, ...)
{
    TCHAR buf[1024];
    va_list ap;
    va_start(ap, fmt);
    wvsprintf(buf, fmt, ap);
    va_end(ap);

    WriteLog(buf);

    TCHAR *copy = new TCHAR[lstrlen(buf) + 1];
    if (!copy) return;
    lstrcpy(copy, buf);
    PostMessage(g_hwnd, WM_APPEND, 0, (LPARAM)copy);
}

static void SetStatus(const TCHAR *fmt, ...)
{
    TCHAR buf[512];
    va_list ap;
    va_start(ap, fmt);
    wvsprintf(buf, fmt, ap);
    va_end(ap);
    if (g_status) SetWindowText(g_status, buf);
}

// ---------------------------------------------------------------------------
// path helpers

static void JoinPath(TCHAR *out, const TCHAR *dir, const TCHAR *name)
{
    int n = lstrlen(dir);
    if (n && dir[n - 1] == _T('\\'))
        wsprintf(out, _T("%s%s"), dir, name);
    else
        wsprintf(out, _T("%s\\%s"), dir, name);
}

static BOOL UnderMD(const TCHAR *path)
{
    if (_tcsnicmp(path, _T("\\MD"), 3) != 0) return FALSE;
    return path[3] == 0 || path[3] == _T('\\');
}

static BOOL IsOsImage(const TCHAR *name)
{
    if (!_tcsicmp(name, _T("NK.bin"))) return TRUE;
    int n = lstrlen(name);
    if (n > 4 && !_tcsicmp(name + n - 4, _T(".nb0"))) return TRUE;
    return FALSE;
}

static const TCHAR *BaseName(const TCHAR *path)
{
    const TCHAR *base = path;
    for (const TCHAR *p = path; *p; p++)
        if (*p == _T('\\')) base = p + 1;
    return base;
}

// ---------------------------------------------------------------------------
// copy engine

static void CopyOneFile(const TCHAR *src, const TCHAR *dst)
{
    if (g_stop) return;

    if (IsOsImage(BaseName(src))) {
        g_skipped++;
        TCHAR msg[MAX_PATH + 32];
        wsprintf(msg, _T("SKIP OS image: %s"), src);
        WriteLog(msg);
        return;
    }

    SetFileAttributes(dst, FILE_ATTRIBUTE_NORMAL);
    if (CopyFile(src, dst, FALSE)) {
        g_files++;
        if ((g_files % 100) == 0)
            SetStatus(_T("copied %d files, %d failed..."), g_files, g_failed);
        return;
    }

    DWORD err = GetLastError();

    // In use (typically a running EXE/DLL). Rename it out of the way, drop the
    // restored copy in its place, and put the original back if that fails too.
    TCHAR old[MAX_PATH];
    wsprintf(old, _T("%s.old"), dst);
    DeleteFile(old);
    if (MoveFile(dst, old)) {
        if (CopyFile(src, dst, FALSE)) {
            g_files++;
            g_locked++;
            DeleteFile(old);          // usually fails while it is still mapped
            WriteLog(_T("REPLACED-IN-USE: "));
            WriteLog(dst);
            return;
        }
        MoveFile(old, dst);           // restore the original name
    }

    g_failed++;
    {
        TCHAR msg[MAX_PATH + 48];
        wsprintf(msg, _T("FAIL err=%d  %s"), (int)err, dst);
        PostLog(_T("%s"), msg);
    }
}

static void CopyDir(const TCHAR *src, const TCHAR *dst)
{
    if (g_stop) return;

    TCHAR pattern[MAX_PATH];
    JoinPath(pattern, src, _T("*"));

    WIN32_FIND_DATA fd;
    HANDLE h = FindFirstFile(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        PostLog(_T("cannot list: %s"), src);
        return;
    }

    do {
        if (g_stop) break;
        if (!lstrcmp(fd.cFileName, _T(".")) || !lstrcmp(fd.cFileName, _T("..")))
            continue;

        TCHAR s[MAX_PATH], d[MAX_PATH];
        JoinPath(s, src, fd.cFileName);
        JoinPath(d, dst, fd.cFileName);

        if (UnderMD(d)) continue;     // never write onto the thumb drive

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (IsOsImage(fd.cFileName)) { g_skipped++; continue; }
            CreateDirectory(d, NULL);
            g_dirs++;
            CopyDir(s, d);
        } else {
            CopyOneFile(s, d);
        }
    } while (FindNextFile(h, &fd));

    FindClose(h);
}

// ---------------------------------------------------------------------------
// source discovery

static BOOL FindSource(void)
{
    lstrcpy(g_src, _T("\\MD\\car radio dump"));
    if (GetFileAttributes(g_src) != (DWORD)-1) return TRUE;

    WIN32_FIND_DATA fd;
    HANDLE h = FindFirstFile(_T("\\MD\\*"), &fd);
    if (h == INVALID_HANDLE_VALUE) return FALSE;

    BOOL found = FALSE;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (_tcsicmp(fd.cFileName, _T("car radio dump")) == 0) {
            wsprintf(g_src, _T("\\MD\\%s"), fd.cFileName);
            found = TRUE;
            break;
        }
    } while (FindNextFile(h, &fd));
    FindClose(h);
    return found;
}

// ---------------------------------------------------------------------------
// worker

static DWORD WINAPI Worker(LPVOID)
{
    PostLog(_T("restore started"));
    PostLog(_T("source: %s"), g_src);
    PostLog(_T("target: %s"), g_dst);
    PostLog(_T("skipping NK.bin/*.nb0 and anything that would write to \\MD"));

    CopyDir(g_src, g_dst);

    PostLog(_T("finished: %d files, %d dirs, %d replaced-in-use, %d skipped, %d failed"),
            g_files, g_dirs, g_locked, g_skipped, g_failed);
    WriteLog(_T("done"));
    PostMessage(g_hwnd, WM_DONE, 0, 0);
    return 0;
}

// ---------------------------------------------------------------------------
// window

static void Layout(HWND hwnd)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right, h = rc.bottom;
    int btn_h = 28, btn_w = 120, margin = 10;

    MoveWindow(GetDlgItem(hwnd, IDC_INFO), margin, margin, w - 2 * margin, 34, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_LOG), margin, margin + 38,
               w - 2 * margin, h - margin * 2 - 38 - btn_h - 30, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_GO), margin, h - margin - btn_h, btn_w, btn_h, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_QUIT), margin + btn_w + 8, h - margin - btn_h,
               btn_w, btn_h, TRUE);
    MoveWindow(GetDlgItem(hwnd, IDC_STATUS), margin * 2 + btn_w * 2 + 8,
               h - margin - btn_h + 4, w - (margin * 3 + btn_w * 2), 20, TRUE);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        CreateWindow(_T("STATIC"),
            _T("Restores \\MD\\car radio dump onto this radio. NK.bin is skipped."),
            WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)IDC_INFO, NULL, NULL);
        CreateWindow(_T("EDIT"), _T(""),
            WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | ES_MULTILINE |
            ES_READONLY | ES_AUTOVSCROLL,
            0, 0, 10, 10, hwnd, (HMENU)IDC_LOG, NULL, NULL);
        g_go = CreateWindow(_T("BUTTON"), _T("RESTORE"),
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            0, 0, 10, 10, hwnd, (HMENU)IDC_GO, NULL, NULL);
        CreateWindow(_T("BUTTON"), _T("Exit"),
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            0, 0, 10, 10, hwnd, (HMENU)IDC_QUIT, NULL, NULL);
        g_status = CreateWindow(_T("STATIC"), _T("ready"),
            WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, hwnd, (HMENU)IDC_STATUS, NULL, NULL);
        Layout(hwnd);
        return 0;

    case WM_SIZE:
        Layout(hwnd);
        return 0;

    case WM_APPEND: {
        TCHAR *s = (TCHAR *)lp;
        int len = GetWindowTextLength(g_log);
        SendMessage(g_log, EM_SETSEL, len, len);
        SendMessage(g_log, EM_REPLACESEL, FALSE, (LPARAM)s);
        SendMessage(g_log, EM_REPLACESEL, FALSE, (LPARAM)_T("\r\n"));
        delete[] s;
        return 0;
    }

    case WM_DONE: {
        g_running = FALSE;
        EnableWindow(g_go, TRUE);
        SetStatus(_T("done"));
        TCHAR msg[512];
        wsprintf(msg,
            _T("Restore finished.\n\n")
            _T("Files copied : %d\n")
            _T("Directories  : %d\n")
            _T("In use, swapped: %d\n")
            _T("Skipped (OS image): %d\n")
            _T("Failed       : %d\n\n")
            _T("Log: \\MD\\radio_restore.log\n\n")
            _T("Reboot the radio. If 'Failed' is not 0, run this again after\n")
            _T("the reboot: some files are locked while they are running."),
            g_files, g_dirs, g_locked, g_skipped, g_failed);
        MessageBox(hwnd, msg, _T("Radio Restore"), MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    case WM_COMMAND:
        if (LOWORD(wp) == IDC_GO && HIWORD(wp) == BN_CLICKED && !g_running) {
            TCHAR msg[512];
            wsprintf(msg,
                _T("Copy the backup onto this radio?\n\n")
                _T("From: %s\nTo:   %s\n\n")
                _T("This overwrites files. NK.bin is skipped."), g_src, g_dst);
            if (MessageBox(hwnd, msg, _T("Radio Restore"),
                           MB_YESNO | MB_ICONWARNING) != IDYES)
                return 0;

            g_running = TRUE;
            EnableWindow(g_go, FALSE);
            SetStatus(_T("working..."));
            PostLog(_T("--- restore requested ---"));
            g_stop = 0;
            g_thread = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
            if (!g_thread) {
                g_running = FALSE;
                EnableWindow(g_go, TRUE);
                MessageBox(hwnd, _T("cannot start worker"), _T("Radio Restore"),
                           MB_OK | MB_ICONERROR);
            }
            return 0;
        }
        if (LOWORD(wp) == IDC_QUIT && HIWORD(wp) == BN_CLICKED) {
            if (g_running && MessageBox(hwnd, _T("Stop the restore?"),
                                        _T("Radio Restore"),
                                        MB_YESNO | MB_ICONQUESTION) != IDYES)
                return 0;
            InterlockedExchange(&g_stop, 1);
            if (g_thread) {
                WaitForSingleObject(g_thread, 5000);
                CloseHandle(g_thread);
                g_thread = NULL;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;

    case WM_CLOSE:
        SendMessage(hwnd, WM_COMMAND, MAKEWPARAM(IDC_QUIT, BN_CLICKED), 0);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPTSTR, int)
{
    if (!FindSource()) {
        MessageBox(NULL,
            _T("Could not find \"car radio dump\" on the thumb drive.\n\n")
            _T("Expected \\MD\\car radio dump."),
            _T("Radio Restore"), MB_OK | MB_ICONERROR);
        return 1;
    }

    g_logfile = CreateFile(_T("\\MD\\radio_restore.log"), GENERIC_WRITE, 0, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    WNDCLASS wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = _T("RadioRestore");
    RegisterClass(&wc);

    g_hwnd = CreateWindow(_T("RadioRestore"), _T("Radio Restore"),
                          WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                          CW_USEDEFAULT, CW_USEDEFAULT, 760, 460,
                          NULL, NULL, hInst, NULL);
    if (!g_hwnd) return 1;

    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    InterlockedExchange(&g_stop, 1);
    if (g_thread) {
        WaitForSingleObject(g_thread, 5000);
        CloseHandle(g_thread);
    }
    if (g_logfile != INVALID_HANDLE_VALUE) CloseHandle(g_logfile);
    return 0;
}

