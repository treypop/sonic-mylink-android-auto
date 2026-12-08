// vncview.cpp v7 - Raw-only performance diagnostic RFB viewer
// VS2008 + StandardSDK_500, MIPSII, PCH off. Deploy to \MD.
//
// V7 performance diagnostic changes:
//   - Advertises Raw encoding only; all Zlib code has been removed.
//   - Uses one RGB565 framebuffer (no front/back buffer swapping).
//   - Logs per-update receive/copy/publish timing, bytes and dirty area.
//   - Logs sampled WM_PAINT timing (last, average and maximum).
//   - Preserves the fullscreen window, Exit button and pointer input.
//
// Rendering is intentionally simple for diagnosis: Raw rectangle rows are
// received into a temporary row buffer, then copied into the single DIB under
// a critical section. WM_PAINT reads that same DIB under the same lock.
//
// Build: no zlib headers, libraries, or source files are needed for this
// diagnostic version. Compile with the existing Windows CE MIPSII settings.
//
// Note: GDI BitBlt is not guaranteed to synchronize to the LCD vertical refresh.
// This reduces redraw work but cannot guarantee elimination of hardware tearing.

#include <winsock.h>
#include <windows.h>
#include "string.h"
#include <stdarg.h>
#include <stdlib.h>

#pragma comment(lib, "coredll.lib")
#pragma comment(lib, "corelibc.lib")
#pragma comment(lib, "winsock.lib")

#define VNC_HOST_A  "192.168.7.2"
#define VNC_PORT    5900
#define FBW         800
#define FBH         480
#define BPP         2
#define STRIDE      (FBW * BPP)
#define FB_BYTES    ((DWORD)STRIDE * FBH)
#define LOGPATH     _T("\\Storage Card\\system\\vncview.log")
#define DESTPATH    _T("\\MD\\vncview.log")
#define ID_EXIT     1001
#define EXIT_BTN_W  64
#define EXIT_BTN_H  26
#define EXIT_MARGIN 6

static HINSTANCE g_hInst = NULL;
static HWND g_hwnd = NULL;
static HWND g_exitBtn = NULL;
static HANDLE g_hThread = NULL;
static LONG g_connected = 0;
static volatile LONG g_run = 1;

static HDC g_memDC = NULL;
static HBITMAP g_memBM = NULL;
static BYTE *g_bits = NULL;

static CRITICAL_SECTION g_fbLock;
static LONG g_fbLockReady = 0;
static HANDLE g_log = INVALID_HANDLE_VALUE;
static int g_logPathIsStorage = 0;
static SOCKET g_sock = INVALID_SOCKET;

static LONG g_updateCount = 0;
static LONG g_paintCount = 0;
static LONG g_pixelSampleLogged = 0;
static DWORD g_paintTotalMs = 0;
static DWORD g_paintMaxMs = 0;

static void LOG(const TCHAR *fmt, ...)
{
    if (g_log == INVALID_HANDLE_VALUE) return;
    TCHAR buf[512];
    va_list ap;
    va_start(ap, fmt);
    wvsprintf(buf, fmt, ap);
    va_end(ap);
    DWORD w;
    DWORD len = wcslen(buf) * sizeof(TCHAR);
    WriteFile(g_log, buf, len, &w, NULL);
    WriteFile(g_log, _T("\r\n"), 4, &w, NULL);
    FlushFileBuffers(g_log);
}

static int recv_all(SOCKET s, BYTE *b, int n)
{
    int got = 0;
    while (got < n) {
        int r = recv(s, (char *)b + got, n - got, 0);
        if (r <= 0) return -1;
        got += r;
    }
    return 0;
}

static int send_all(SOCKET s, const BYTE *b, int n)
{
    int sent = 0;
    while (sent < n) {
        int r = send(s, (const char *)b + sent, n - sent, 0);
        if (r <= 0) return -1;
        sent += r;
    }
    return 0;
}

static void put16(BYTE *&p, WORD v)
{
    p[0] = (BYTE)(v >> 8);
    p[1] = (BYTE)v;
    p += 2;
}

static void put32(BYTE *&p, DWORD v)
{
    p[0] = (BYTE)(v >> 24);
    p[1] = (BYTE)(v >> 16);
    p[2] = (BYTE)(v >> 8);
    p[3] = (BYTE)v;
    p += 4;
}

static void send_ptr(WORD x, WORD y, BYTE btns)
{
    if (g_sock == INVALID_SOCKET) return;
    if (x >= FBW) x = FBW - 1;
    if (y >= FBH) y = FBH - 1;
    BYTE m[6];
    BYTE *p = m;
    *p++ = 5;
    *p++ = btns;
    put16(p, x);
    put16(p, y);
    send_all(g_sock, m, 6);
}

static void send_fur(SOCKET s, WORD incremental)
{
    BYTE m[10];
    BYTE *p = m;
    *p++ = 3;
    *p++ = (BYTE)incremental;
    put16(p, 0);
    put16(p, 0);
    put16(p, FBW);
    put16(p, FBH);
    send_all(s, m, 10);
}

static int CreateFramebuffer(HDC *dc, HBITMAP *bm, BYTE **bits)
{
    struct {
        BITMAPINFOHEADER h;
        DWORD mask[3];
    } bi;

    memset(&bi, 0, sizeof(bi));
    bi.h.biSize = sizeof(BITMAPINFOHEADER);
    bi.h.biWidth = FBW;
    bi.h.biHeight = -FBH;
    bi.h.biPlanes = 1;
    bi.h.biBitCount = 16;
    bi.h.biCompression = BI_BITFIELDS;
    bi.mask[0] = 0xF800;
    bi.mask[1] = 0x07E0;
    bi.mask[2] = 0x001F;

    *dc = CreateCompatibleDC(NULL);
    if (!*dc) return 0;

    *bm = CreateDIBSection(*dc, (BITMAPINFO *)&bi, DIB_RGB_COLORS,
                           (void **)bits, NULL, 0);
    if (!*bm || !*bits) {
        if (*bm) DeleteObject(*bm);
        DeleteDC(*dc);
        *dc = NULL;
        *bm = NULL;
        *bits = NULL;
        return 0;
    }
    SelectObject(*dc, *bm);
    memset(*bits, 0, FB_BYTES);
    return 1;
}

// Dirty rectangle is clipped to the framebuffer and expressed as exclusive
// right/bottom coordinates. Pixel data is already in the single DIB.
static void PublishFramebuffer(const RECT *dirty)
{
    if (!dirty) return;

    RECT r = *dirty;
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > FBW) r.right = FBW;
    if (r.bottom > FBH) r.bottom = FBH;
    if (r.right <= r.left || r.bottom <= r.top) return;

    InvalidateRect(g_hwnd, &r, FALSE);
}

static void LogPixelSample(const BYTE *data, DWORD length)
{
    TCHAR sample[128];
    DWORD i, count = length < 32 ? length : 32;
    int pos = 0;

    sample[0] = 0;
    for (i = 0; i < count && pos < 120; i++) {
        pos += wsprintf(sample + pos, _T("%02X "), data[i]);
    }
    LOG(_T("first pixel bytes (%lu): %s"), count, sample);
}

static DWORD WINAPI VncThread(LPVOID)
{
    WSADATA wd;
    WSAStartup(0x0101, &wd);
    char hostA[] = VNC_HOST_A;

    for (int attempt = 1; attempt <= 8 && g_run; attempt++) {
        LOG(_T("--- attempt %d (RGB565 Raw-only performance diagnostic) ---"), attempt);
        if (g_hwnd) SetWindowText(g_hwnd, _T("VNC: connecting..."));

        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) {
            LOG(_T("socket fail"));
            Sleep(5000);
            continue;
        }
        g_sock = s;

        SOCKADDR_IN sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(VNC_PORT);
        sa.sin_addr.s_addr = inet_addr(hostA);

        // Throughput on this link is window-limited (~1.9 MB/s measured), so ask for
        // a large receive buffer BEFORE connect(): the window is advertised in the
        // SYN. If the stack caps it, the log shows what we actually got.
        {
            int rcv = 262144;
            if (setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcv, sizeof(rcv)) != 0)
                LOG(_T("SO_RCVBUF request %d failed err=%ld"), rcv, WSAGetLastError());
            int got = 0, optlen = sizeof(got);
            if (getsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&got, &optlen) == 0)
                LOG(_T("SO_RCVBUF effective %d bytes"), got);
            int one = 1;
            if (setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one,
                           sizeof(one)) != 0)
                LOG(_T("TCP_NODELAY failed err=%ld"), WSAGetLastError());
        }

        if (connect(s, (SOCKADDR *)&sa, sizeof(sa)) != 0) {
            LOG(_T("connect fail err=%ld"), WSAGetLastError());
            closesocket(s); g_sock = INVALID_SOCKET;
            Sleep(5000);
            continue;
        }
        LOG(_T("tcp connected"));

        BYTE b[512];
        if (recv_all(s, b, 12)) goto drop;
        b[11] = 0;
        LOG(_T("server version: %S"), b);
        memcpy(b, "RFB 003.008\n", 12);
        if (send_all(s, b, 12)) goto drop;

        BYTE nsec;
        if (recv_all(s, &nsec, 1)) goto drop;
        if (nsec == 0) {
            DWORD len;
            if (recv_all(s, (BYTE *)&len, 4)) goto drop;
            len = ntohl(len);
            if (len > 200) len = 200;
            if (recv_all(s, b, (int)len)) goto drop;
            b[len] = 0;
            LOG(_T("security fail: %S"), b);
            goto drop;
        }
        if (nsec > sizeof(b)) goto drop;
        if (recv_all(s, b, nsec)) goto drop;

        int haveNone = 0;
        for (int i = 0; i < nsec; i++) if (b[i] == 1) haveNone = 1;
        if (!haveNone) {
            LOG(_T("no None security"));
            goto drop;
        }

        BYTE one = 1;
        if (send_all(s, &one, 1)) goto drop;
        DWORD secres;
        if (recv_all(s, (BYTE *)&secres, 4) || ntohl(secres) != 0) goto drop;
        LOG(_T("security ok"));

        BYTE ci = 1;
        if (send_all(s, &ci, 1)) goto drop;
        if (recv_all(s, b, 4)) goto drop;

        WORD sw = (b[0] << 8) | b[1];
        WORD sh = (b[2] << 8) | b[3];
        BYTE serverPF[16];
        if (recv_all(s, serverPF, 16)) goto drop;

        LOG(_T("server pixel format bpp=%d depth=%d endian=%d truecolor=%d"),
            serverPF[0], serverPF[1], serverPF[2], serverPF[3]);
        LOG(_T("server maxima R=%d G=%d B=%d shifts R=%d G=%d B=%d"),
            (serverPF[4] << 8) | serverPF[5],
            (serverPF[6] << 8) | serverPF[7],
            (serverPF[8] << 8) | serverPF[9],
            serverPF[10], serverPF[11], serverPF[12]);

        DWORD namelen;
        if (recv_all(s, (BYTE *)&namelen, 4)) goto drop;
        namelen = ntohl(namelen);
        if (namelen > 200) namelen = 200;
        if (recv_all(s, b, (int)namelen)) goto drop;
        b[namelen] = 0;
        LOG(_T("serverinit %dx%d '%S'"), sw, sh, b);
        if (sw != FBW || sh != FBH)
            LOG(_T("WARNING server size differs from configured framebuffer"));

        // SetPixelFormat: 16-bit RGB565, little-endian, true colour.
        {
            BYTE m[20]; BYTE *p = m;
            *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 0;
            *p++ = 16; *p++ = 16; *p++ = 0; *p++ = 1;
            put16(p, 31); put16(p, 63); put16(p, 31);
            *p++ = 11; *p++ = 5; *p++ = 0;
            *p++ = 0; *p++ = 0; *p++ = 0;
            if (send_all(s, m, 20)) goto drop;
        }
        // SetEncodings: advertise only mandatory Raw encoding (0).
        // The server must send uncompressed pixel bytes for every rectangle.
        {
            BYTE m[8]; BYTE *p = m;
            *p++ = 2; *p++ = 0; put16(p, 1);
            put32(p, 0);
            if (send_all(s, m, 8)) goto drop;
        }

        LOG(_T("RGB565 requested, Raw encoding only"));
        send_fur(s, 0);
        InterlockedExchange(&g_connected, 1);
        if (g_hwnd) SetWindowText(g_hwnd, _T("VNC: connected RGB565"));
        LOG(_T("recv loop"));

        while (g_run) {
            DWORD msgStart = GetTickCount();
            BYTE t;
            if (recv_all(s, &t, 1)) break;

            if (t == 0) {
                DWORD updateStart = msgStart;
                DWORD recvMs = 0;
                DWORD copyMs = 0;
                DWORD updateBytes = 4; // message type plus update header
                DWORD ioStart = GetTickCount();
                BYTE hdr[3];
                if (recv_all(s, hdr, 3)) break;
                recvMs += GetTickCount() - ioStart;
                updateBytes += 3;
                int nrect = (hdr[1] << 8) | hdr[2];
                LONG updateNo = InterlockedIncrement(&g_updateCount);

                LOG(_T("FramebufferUpdate #%ld: padding=%d rects=%d"),
                    updateNo, hdr[0], nrect);

                RECT dirty;
                dirty.left = FBW; dirty.top = FBH;
                dirty.right = 0; dirty.bottom = 0;
                int haveDirty = 0;

                for (int r = 0; r < nrect; r++) {
                    BYTE rh[12];
                    ioStart = GetTickCount();
                    if (recv_all(s, rh, 12)) goto out;
                    recvMs += GetTickCount() - ioStart;
                    updateBytes += 12;

                    WORD rx = (rh[0] << 8) | rh[1];
                    WORD ry = (rh[2] << 8) | rh[3];
                    WORD rw = (rh[4] << 8) | rh[5];
                    WORD rhh = (rh[6] << 8) | rh[7];
                    LONG enc = (LONG)(((DWORD)rh[8] << 24) |
                                      ((DWORD)rh[9] << 16) |
                                      ((DWORD)rh[10] << 8) | (DWORD)rh[11]);

                    // This diagnostic client deliberately supports Raw only.
                    if (enc != 0) {
                        LOG(_T("ERROR: expected Raw encoding 0, received %ld"), enc);
                        goto out;
                    }

                    if (rw == 0 || rhh == 0 || rw > FBW || rhh > FBH ||
                        (DWORD)rw * (DWORD)rhh * BPP > FB_BYTES) {
                        LOG(_T("ERROR: invalid rectangle size %dx%d"), rw, rhh);
                        goto out;
                    }

                    WORD clippedW = rw;
                    WORD clippedH = rhh;
                    if (rx >= FBW || ry >= FBH) {
                        clippedW = 0; clippedH = 0;
                    } else {
                        if ((DWORD)rx + clippedW > FBW)
                            clippedW = (WORD)(FBW - rx);
                        if ((DWORD)ry + clippedH > FBH)
                            clippedH = (WORD)(FBH - ry);
                    }

                    BYTE rowbuf[FBW * BPP];
                    for (WORD row = 0; row < rhh; row++) {
                        ioStart = GetTickCount();
                        if (recv_all(s, rowbuf, rw * BPP)) goto out;
                        recvMs += GetTickCount() - ioStart;
                        updateBytes += (DWORD)rw * BPP;

                        if (row == 0 && !InterlockedExchange(&g_pixelSampleLogged, 1))
                            LogPixelSample(rowbuf, (DWORD)rw * BPP);

                        if (row < clippedH && clippedW) {
                            DWORD copyStart = GetTickCount();
                            EnterCriticalSection(&g_fbLock);
                            BYTE *dst = g_bits +
                                (DWORD)(ry + row) * STRIDE + (DWORD)rx * BPP;
                            memcpy(dst, rowbuf, (DWORD)clippedW * BPP);
                            LeaveCriticalSection(&g_fbLock);
                            copyMs += GetTickCount() - copyStart;
                        }
                    }

                    if (clippedW && clippedH) {
                        RECT rr;
                        rr.left = rx; rr.top = ry;
                        rr.right = rx + clippedW;
                        rr.bottom = ry + clippedH;
                        if (!haveDirty) {
                            dirty = rr;
                            haveDirty = 1;
                        } else {
                            if (rr.left < dirty.left) dirty.left = rr.left;
                            if (rr.top < dirty.top) dirty.top = rr.top;
                            if (rr.right > dirty.right) dirty.right = rr.right;
                            if (rr.bottom > dirty.bottom) dirty.bottom = rr.bottom;
                        }
                    }
                }

                if (haveDirty) {
                    DWORD publishStart = GetTickCount();
                    PublishFramebuffer(&dirty);
                    DWORD publishMs = GetTickCount() - publishStart;
                    DWORD totalMs = GetTickCount() - updateStart;
                    DWORD otherMs = totalMs > (recvMs + copyMs + publishMs) ?
                                    totalMs - recvMs - copyMs - publishMs : 0;
                    DWORD dirtyPixels = (DWORD)(dirty.right - dirty.left) *
                                        (DWORD)(dirty.bottom - dirty.top);
                    LOG(_T("PERF update=%ld total=%lu ms recv=%lu ms copy=%lu ms publish=%lu ms other=%lu ms bytes=%lu rects=%d dirty=%lu px"),
                        updateNo, totalMs, recvMs, copyMs, publishMs, otherMs,
                        updateBytes, nrect, dirtyPixels);
                } else {
                    DWORD totalMs = GetTickCount() - updateStart;
                    LOG(_T("PERF update=%ld total=%lu ms recv=%lu ms bytes=%lu rects=%d dirty=0"),
                        updateNo, totalMs, recvMs, updateBytes, nrect);
                }

                send_fur(s, 1);
            }
            else if (t == 1) {
                BYTE cm[5];
                if (recv_all(s, cm, 5)) break;
                int n = (cm[3] << 8) | cm[4];
                for (int k = 0; k < n * 6; ) {
                    BYTE tmp[128];
                    int c = (n * 6 - k) > 128 ? 128 : (n * 6 - k);
                    if (recv_all(s, tmp, c)) goto out;
                    k += c;
                }
            }
            else if (t == 2) {
                // Bell message: no payload.
            }
            else if (t == 3) {
                BYTE cm[7];
                if (recv_all(s, cm, 7)) break;
                DWORD len = ((DWORD)cm[3] << 24) |
                            ((DWORD)cm[4] << 16) |
                            ((DWORD)cm[5] << 8) | (DWORD)cm[6];
                while (len) {
                    BYTE tmp[128];
                    DWORD c = len > sizeof(tmp) ? sizeof(tmp) : len;
                    if (recv_all(s, tmp, (int)c)) goto out;
                    len -= c;
                }
            }
            else {
                LOG(_T("unknown msg %d"), t);
                break;
            }
        }

out:
        InterlockedExchange(&g_connected, 0);
        closesocket(s);
        g_sock = INVALID_SOCKET;
        if (g_hwnd) SetWindowText(g_hwnd, _T("VNC: disconnected"));
        LOG(_T("session ended"));
        continue;

drop:
        closesocket(s);
        g_sock = INVALID_SOCKET;
        InterlockedExchange(&g_connected, 0);
        Sleep(5000);
    }

    WSACleanup();
    g_hThread = NULL;
    return 0;
}

static void StartThread()
{
    if (g_hThread) return;
    DWORD tid;
    g_hThread = CreateThread(NULL, 0, VncThread, NULL, 0, &tid);
}

// ---------------------------------------------------------------------------
// CmnDll IPC glue (v8)
//
// AppLink starts us as  " -d<x> -l<y> -i<z>".  The -i value is our slot in
// CmnDll's 69-entry process table; our window class name must equal
// IpcGetProcessName(z) (i.e. "AppClient<z>") or AppLink's FindWindow() fails
// and the app is considered dead.
//
// AppLink also expects the app to report APP_DISCONNECTED (0x69) to AppLink
// (index 42) before it exits.  Without that its per-app launch status stays at
// 1 (launching) or 2 (launched) and CAppManager::LaunchAppIdx refuses to start
// the app again, logging "not terminated app_%d".
// ---------------------------------------------------------------------------
// Message numbers are DIRECTION dependent.  AppPdr's jump table defines
// AppLink->app; AppLink's client dispatch table (0x65778, 37 entries) defines
// app->AppLink with the same numbers meaning different things.
//
//   AppLink -> app            app -> AppLink
//   0x65 REQ_TERMINATE        0x65 ALINK_ALIVE
//   0x66 SHOW                 0x66 ALINK_TERMINATED
//   0x67 HIDE                 0x67 ALINK_SHOW_ACK
//   0x68 APP_CONNECTED        0x68 ALINK_BACK
//   0x69 APP_DISCONNECTED     0x69 ALINK_FINALIZED
//   0x73 REQ_FINALIZE         0x73 APP_TERMINATED
//
// ALINK_TERMINATED is the one that matters: its handler calls
// CAppDB::SetAppLaunchSts(idx, 0) via TerminateAppEnd, which is what allows
// LaunchAppIdx to start us again.  Sending only FINALIZED leaves the status
// stuck and the next launch dies with "not terminated app_%d".
#define IPC_MSG_WM                0x8064  // WM_APP+0x64, CmnDll's IPC message
#define IPC_IDX_APPLINK           42      // AppLink slot in the process table

#define ALINK2APP_REQ_TERMINATE   0x65
#define ALINK2APP_SHOW            0x66
#define ALINK2APP_HIDE            0x67
#define ALINK2APP_APP_CONNECTED   0x68
#define ALINK2APP_REQ_FINALIZE    0x73

#define APP2ALINK_ALIVE           0x65
#define APP2ALINK_TERMINATED      0x66
#define APP2ALINK_FINALIZED       0x69

// Exit-button behaviour: always terminate, and report ALINK_TERMINATED +
// ALINK_FINALIZED first. AppLink's AppClient_Terminated handler runs
// TerminateAppEnd(), which is the only thing that resets our launch status, and
// that is what lets the Pandora tile start us again.
// (The MirrorLink/AppTm slot wanted hide-instead-of-exit; we no longer use it.)

typedef struct {
    unsigned short src;
    unsigned short pad0;
    unsigned short cmd;
    unsigned short pad1;
    unsigned long  len;
    const void    *data;
} IPC_MSG_T;

typedef BOOL       (*PFN_IpcPostMsg)(int src, int dst, int cmd, int size, const void *data);
typedef IPC_MSG_T* (*PFN_IpcGetMsg)(IPC_MSG_T *out, UINT msg, WPARAM wp, LPARAM *plp);
typedef LPCWSTR    (*PFN_IpcGetProcessName)(int idx);

static HMODULE g_cmn = NULL;
static PFN_IpcPostMsg g_pIpcPostMsg = NULL;
static PFN_IpcGetMsg g_pIpcGetMsg = NULL;
static PFN_IpcGetProcessName g_pIpcGetProcessName = NULL;
static int g_ipcIndex = -1;
static HWND g_ipcHwnd = NULL;
static LONG g_ipcNotified = 0;

// Walks the command line looking for "-i<number>".  Returns -1 if absent.
static int ParseIpcIndex(LPCTSTR cmd)
{
    if (!cmd) return -1;
    const TCHAR *p = cmd;
    while (*p) {
        while (*p == _T(' ')) p++;
        if (!*p) break;
        if (p[0] == _T('-') && p[1] == _T('i')) {
            int v = 0;
            const TCHAR *q = p + 2;
            while (*q >= _T('0') && *q <= _T('9')) {
                v = v * 10 + (int)(*q - _T('0'));
                q++;
            }
            if (q != p + 2) return v;
        }
        while (*p && *p != _T(' ')) p++;
    }
    return -1;
}

// Tells AppLink that this app is going away so it may launch us again later.
// ALINK_TERMINATED (0x66) is what resets CAppDB's launch status to 0;
// ALINK_FINALIZED (0x69) is the follow-up the real AppPdr sends.
static void IpcNotifyDisconnected(void)
{
    if (!g_pIpcPostMsg || g_ipcIndex < 0) return;
    if (InterlockedExchange(&g_ipcNotified, 1)) return;
    BOOL a = g_pIpcPostMsg(g_ipcIndex, IPC_IDX_APPLINK,
                           APP2ALINK_TERMINATED, 0, NULL);
    BOOL b = g_pIpcPostMsg(g_ipcIndex, IPC_IDX_APPLINK,
                           APP2ALINK_FINALIZED, 0, NULL);
    LOG(_T("IPC TERMINATED(0x66)=%d FINALIZED(0x69)=%d err=%ld"),
        a, b, GetLastError());
}

// Periodic keepalive, mirrors AppPdr's timer.  AppLink uses ALINK_ALIVE to
// decide which app currently owns the device.
static void IpcSendAlive(void)
{
    if (!g_pIpcPostMsg || g_ipcIndex < 0) return;
    g_pIpcPostMsg(g_ipcIndex, IPC_IDX_APPLINK, APP2ALINK_ALIVE, 0, NULL);
}

// Window procedure for the IPC-only window.  AppLink finds this window with
// FindWindow("AppClient<z>", NULL); it is never shown.
static LRESULT CALLBACK IpcWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if ((msg == IPC_MSG_WM || msg == WM_COPYDATA) && g_pIpcGetMsg) {
        IPC_MSG_T m;
        TCHAR hex[40];
        int hpos = 0;
        memset(&m, 0, sizeof(m));
        g_pIpcGetMsg(&m, msg, wp, &lp);

        hex[0] = 0;
        if (m.data && m.len) {
            const BYTE *pb = (const BYTE *)m.data;
            unsigned int i, n = m.len > 8 ? 8 : (unsigned int)m.len;
            for (i = 0; i < n; i++)
                hpos += wsprintf(hex + hpos, _T("%02X "), pb[i]);
        }
        LOG(_T("IPC src=%u cmd=0x%02X len=%lu [%s]"), m.src, m.cmd, m.len, hex);

        switch (m.cmd) {
        case ALINK2APP_SHOW:
            if (g_hwnd) {
                ShowWindow(g_hwnd, SW_SHOW);
                SetForegroundWindow(g_hwnd);
                LOG(_T("IPC SHOW"));
            }
            break;

        case ALINK2APP_HIDE:
            if (g_hwnd) {
                ShowWindow(g_hwnd, SW_HIDE);
                LOG(_T("IPC HIDE"));
            }
            break;

        case ALINK2APP_REQ_TERMINATE:
        case ALINK2APP_REQ_FINALIZE:
            LOG(_T("IPC terminate requested (0x%02X)"), m.cmd);
            IpcNotifyDisconnected();
            if (g_hwnd) DestroyWindow(g_hwnd);
            else PostQuitMessage(0);
            break;

        case ALINK2APP_APP_CONNECTED:
            LOG(_T("IPC APP_CONNECTED"));
            break;
        }
        return 0;
    }
    return DefWindowProc(hWnd, msg, wp, lp);
}

static void IpcInit(LPCTSTR cmdline)
{
    g_ipcIndex = ParseIpcIndex(cmdline);
    LOG(_T("cmdline '%s' -> ipc index %d"), cmdline ? cmdline : _T(""), g_ipcIndex);
    if (g_ipcIndex < 0) {
        LOG(_T("no -i argument: running without IPC registration"));
        return;
    }

    g_cmn = LoadLibrary(_T("CmnDll.dll"));
    if (!g_cmn) {
        LOG(_T("LoadLibrary(CmnDll.dll) failed %ld"), GetLastError());
        return;
    }
    g_pIpcPostMsg        = (PFN_IpcPostMsg)GetProcAddress(g_cmn, _T("IpcPostMsg"));
    g_pIpcGetMsg         = (PFN_IpcGetMsg)GetProcAddress(g_cmn, _T("IpcGetMsg"));
    g_pIpcGetProcessName = (PFN_IpcGetProcessName)GetProcAddress(g_cmn, _T("IpcGetProcessName"));
    if (!g_pIpcPostMsg || !g_pIpcGetMsg || !g_pIpcGetProcessName) {
        LOG(_T("CmnDll IPC exports missing"));
        return;
    }

    LPCWSTR name = g_pIpcGetProcessName(g_ipcIndex);
    if (!name || !name[0]) {
        LOG(_T("IpcGetProcessName(%d) returned nothing"), g_ipcIndex);
        return;
    }
    LOG(_T("registering IPC class '%s'"), name);

    WNDCLASS iwc;
    memset(&iwc, 0, sizeof(iwc));
    iwc.lpfnWndProc = IpcWndProc;
    iwc.hInstance = g_hInst;
    iwc.lpszClassName = name;
    RegisterClass(&iwc);

    // Never shown; exists only so FindWindow can locate us.
    g_ipcHwnd = CreateWindow(name, name, 0, 0, 0, 0, 0,
                             NULL, NULL, g_hInst, NULL);
    if (!g_ipcHwnd) {
        LOG(_T("IPC window create failed %ld"), GetLastError());
        return;
    }
    LOG(_T("IPC window ready 0x%08lX"), (DWORD)g_ipcHwnd);
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        InitializeCriticalSection(&g_fbLock);
        g_fbLockReady = 1;
        if (!CreateFramebuffer(&g_memDC, &g_memBM, &g_bits)) {
            LOG(_T("single framebuffer create failed"));
            return -1;
        }
        LOG(_T("single RGB565 framebuffer created: %lu bytes"), FB_BYTES);
        StartThread();

        // Keep this as a real child button. It consumes its own tap, so the
        // click closes the viewer instead of becoming an RFB pointer event.
        g_exitBtn = CreateWindow(_T("BUTTON"), _T("Exit"),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON | BS_CENTER,
            FBW - EXIT_BTN_W - EXIT_MARGIN, EXIT_MARGIN,
            EXIT_BTN_W, EXIT_BTN_H,
            hWnd, (HMENU)ID_EXIT, g_hInst, NULL);
        if (!g_exitBtn) LOG(_T("Exit button create failed"));

        // Keepalive, same idea as AppPdr's timer.  AppLink expects the active
        // app to report ALINK_ALIVE periodically.
        SetTimer(hWnd, 1, 5000, NULL);
        return 0;

    case WM_TIMER:
        if (wp == 1) {
            LOG(_T("IPC ALIVE tick"));
            IpcSendAlive();
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        LONG paintNo = InterlockedIncrement(&g_paintCount);
        DWORD paintStart = GetTickCount();
        if (paintNo <= 20 || (paintNo % 100) == 0) {
            LOG(_T("WM_PAINT #%ld invalid=(%d,%d)-(%d,%d)"),
                paintNo, ps.rcPaint.left, ps.rcPaint.top,
                ps.rcPaint.right, ps.rcPaint.bottom);
        }
        if (g_fbLockReady) EnterCriticalSection(&g_fbLock);

        RECT rc;
        GetClientRect(hWnd, &rc);
        if (g_memDC) {
            if (rc.right == FBW && rc.bottom == FBH) {
                // BeginPaint clips hdc to the invalid region. Copy only its
                // bounding rectangle from the same coordinates in the buffer.
                int w = ps.rcPaint.right - ps.rcPaint.left;
                int h = ps.rcPaint.bottom - ps.rcPaint.top;
                if (w > 0 && h > 0) {
                    BitBlt(hdc, ps.rcPaint.left, ps.rcPaint.top, w, h,
                           g_memDC, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
                }
            } else {
                // Fallback for a resized window; the paint DC clips the result.
                StretchBlt(hdc, 0, 0, rc.right, rc.bottom,
                           g_memDC, 0, 0, FBW, FBH, SRCCOPY);
            }
        }

        if (g_fbLockReady) LeaveCriticalSection(&g_fbLock);
        DWORD paintMs = GetTickCount() - paintStart;
        g_paintTotalMs += paintMs;
        if (paintMs > g_paintMaxMs) g_paintMaxMs = paintMs;
        if ((paintNo % 10) == 0) {
            LOG(_T("PERF paint=%ld last=%lu ms avg=%lu ms max=%lu ms"),
                paintNo, paintMs, g_paintTotalMs / (DWORD)paintNo, g_paintMaxMs);
        }
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN:
        if (g_connected) {
            SetCapture(hWnd);
            send_ptr((WORD)LOWORD(lp), (WORD)HIWORD(lp), 1);
        }
        return 0;

    case WM_MOUSEMOVE:
        if (g_connected && (wp & MK_LBUTTON))
            send_ptr((WORD)LOWORD(lp), (WORD)HIWORD(lp), 1);
        return 0;

    case WM_LBUTTONUP:
        if (g_connected) {
            send_ptr((WORD)LOWORD(lp), (WORD)HIWORD(lp), 0);
            ReleaseCapture();
        }
        return 0;

    case WM_COMMAND:
        // BN_CLICKED from the child Exit button.
        if (LOWORD(wp) == ID_EXIT && HIWORD(wp) == BN_CLICKED) {
            LOG(_T("Exit pressed: terminating (launch status will be reset)"));
            DestroyWindow(hWnd);
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hWnd, 1);
        // Tell AppLink we are going away, otherwise it keeps our launch status
        // at "launched" and refuses to start us again (see IpcInit note).
        IpcNotifyDisconnected();
        if (g_ipcHwnd) {
            DestroyWindow(g_ipcHwnd);
            g_ipcHwnd = NULL;
        }
        g_run = 0;
        if (g_sock != INVALID_SOCKET) {
            shutdown(g_sock, 2); // SD_BOTH; numeric value for this CE SDK
            closesocket(g_sock);
            g_sock = INVALID_SOCKET;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hWnd, msg, wp, lp);
}

// ---- TCP parameter probe and optional tuning ------------------------------
//
// Measured baseline on this unit (2026-11-23), and confirmed against the ROM
// registry blob in NK.bin by the dump analysis:
//
//   TcpWindowSize = 32768   (also the ROM default)
//   Tcp1323Opts   absent    => no window scaling => 16-bit window field
//   ping RTT      ~16.7 ms
//
// Throughput is window/RTT, so 32 KB / 16.7 ms ~= 2 MB/s, and the viewer's
// SO_RCVBUF is clamped by the stack default rather than the socket option.
// tcpstk.dll reads Tcp1323Opts, TcpWindowSize, GlobalMaxTcpWindowSize and the
// per-adapter ACK knobs, so this is a configuration fix, not a stack rewrite.
// The radio's USB host adapter is the Jungo NCM device: Comm\JNETDEV1.
//
// The tuner is dormant unless a marker is present NEXT TO THE EXECUTABLE
// (\Storage Card\system\tcp_tune.txt when the viewer is AppPdr.exe there):
//   "off"    -> restore TcpWindowSize=32768, drop the other two
//   "tier1"  -> TcpWindowSize=65534, no scaling (safe, ~3.5 MB/s)
//   anything -> tier2: 262144 + GlobalMaxTcpWindowSize + Tcp1323Opts=1
// The marker is renamed to tcp_tune.done after one application, and a radio
// reboot is required for the values to take effect.
#define TCP_PARMS_KEY  _T("Comm\\Tcpip\\Parms")
#define TCP_DEV_KEY    _T("Comm\\JNETDEV1\\Parms\\TCPIP")

static void LogValue(HKEY key, const TCHAR *subkey, const TCHAR *name)
{
    BYTE buf[128];
    DWORD type = 0, sz = sizeof(buf);
    LONG q = RegQueryValueEx(key, name, NULL, &type, buf, &sz);
    if (q != ERROR_SUCCESS) {
        LOG(_T("TCP %s\\%s = <absent, err %ld>"), subkey, name, q);
        return;
    }
    if (type == REG_DWORD && sz >= sizeof(DWORD)) {
        DWORD v;
        memcpy(&v, buf, sizeof(v));
        if (lstrcmpi(name, _T("DhcpIPAddress")) == 0) {
            LOG(_T("TCP %s\\%s = %lu.%lu.%lu.%lu (0x%08lX)"), subkey, name,
                (unsigned long)(v & 0xFF), (unsigned long)((v >> 8) & 0xFF),
                (unsigned long)((v >> 16) & 0xFF), (unsigned long)((v >> 24) & 0xFF),
                (unsigned long)v);
        } else {
            LOG(_T("TCP %s\\%s = %lu"), subkey, name, (unsigned long)v);
        }
        return;
    }
    if (type == REG_SZ) {
        if (sz > sizeof(buf) - sizeof(TCHAR))
            sz = sizeof(buf) - sizeof(TCHAR);
        ((TCHAR *)buf)[sz / sizeof(TCHAR)] = 0;
        LOG(_T("TCP %s\\%s = '%s'"), subkey, name, (TCHAR *)buf);
        return;
    }
    LOG(_T("TCP %s\\%s = <type %lu, %lu bytes>"), subkey, name,
        (unsigned long)type, (unsigned long)sz);
}

static void LogKeyValues(const TCHAR *subkey, const TCHAR *const *names,
                         unsigned count)
{
    HKEY key;
    LONG r = RegOpenKeyEx(HKEY_LOCAL_MACHINE, subkey, 0, 0, &key);
    if (r != ERROR_SUCCESS) {
        LOG(_T("TCP %s: RegOpenKeyEx failed %ld"), subkey, r);
        return;
    }
    for (unsigned i = 0; i < count; i++)
        LogValue(key, subkey, names[i]);
    RegCloseKey(key);
}

static void LogTcpParams(void)
{
    static const TCHAR *const global_names[] = {
        _T("TcpWindowSize"), _T("Tcp1323Opts"), _T("GlobalMaxTcpWindowSize"),
        _T("TcpDelAckTicks"), _T("TcpACKFrequency"), _T("TcpInitialRTT"),
        _T("TcpMaxDataRetransmissions")
    };
    static const TCHAR *const dev_names[] = {
        _T("DhcpIPAddress"), _T("TcpWindowSize"), _T("Tcp1323Opts"),
        _T("GlobalMaxTcpWindowSize"), _T("TcpDelAckTicks"), _T("TcpACKFrequency"),
        _T("TcpInitialRTT")
    };
    LogKeyValues(TCP_PARMS_KEY, global_names,
                 sizeof(global_names) / sizeof(global_names[0]));
    LogKeyValues(TCP_DEV_KEY, dev_names, sizeof(dev_names) / sizeof(dev_names[0]));
}

static void SetDword(HKEY key, const TCHAR *name, DWORD value, int *ok)
{
    LONG r = RegSetValueEx(key, name, 0, REG_DWORD, (const BYTE *)&value, sizeof(value));
    if (r == ERROR_SUCCESS) {
        LOG(_T("TCP tune: %s = %lu"), name, (unsigned long)value);
    } else {
        LOG(_T("TCP tune: %s = %lu FAILED err %ld"), name, (unsigned long)value, r);
        *ok = 0;
    }
}

static void DelValue(HKEY key, const TCHAR *name)
{
    LONG r = RegDeleteValue(key, name);
    if (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND)
        LOG(_T("TCP tune: %s removed"), name);
    else
        LOG(_T("TCP tune: remove %s failed err %ld"), name, r);
}

static void MarkerPath(TCHAR *out, const TCHAR *name)
{
    TCHAR exe[MAX_PATH];
    out[0] = 0;
    if (GetModuleFileName(NULL, exe, MAX_PATH) > 0) {
        TCHAR *slash = _tcsrchr(exe, _T('\\'));
        if (slash) {
            *slash = 0;
            wsprintf(out, _T("%s\\%s"), exe, name);
            return;
        }
    }
    wsprintf(out, _T("\\Storage Card\\system\\%s"), name);
}

static void ApplyTcpTuning(void)
{
    TCHAR marker[MAX_PATH], done[MAX_PATH];
    MarkerPath(marker, _T("tcp_tune.txt"));
    MarkerPath(done, _T("tcp_tune.done"));

    DWORD attr = GetFileAttributes(marker);
    LOG(_T("TCP tune: checked '%s' attr=0x%08lX err=%ld"), marker,
        (unsigned long)attr, GetLastError());
    if (attr == (DWORD)-1)
        return;                                  // not armed

    char buf[32];
    DWORD got = 0;
    memset(buf, 0, sizeof(buf));
    HANDLE h = CreateFile(marker, GENERIC_READ, FILE_SHARE_READ, NULL,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        ReadFile(h, buf, sizeof(buf) - 1, &got, NULL);
        CloseHandle(h);
    }
    // Take the first token, trimmed and NUL-terminated, so a stray CR/LF or a
    // BOM-ish prefix cannot change the meaning. Compared literally:
    //   off | tier1 | tier2      (anything else is reported and treated as tier2)
    char *tok = buf;
    while (*tok == ' ' || *tok == '\t' || *tok == '\r' || *tok == '\n')
        tok++;
    char *end = tok;
    while (*end && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n')
        end++;
    *end = 0;

    TCHAR shown[32];
    int n = 0;
    for (; n < 31 && tok[n]; n++)
        shown[n] = (TCHAR)(unsigned char)tok[n];
    shown[n] = 0;

    int tier = 2;
    if (_stricmp(tok, "off") == 0)
        tier = 0;
    else if (_stricmp(tok, "tier1") == 0)
        tier = 1;
    else if (_stricmp(tok, "tier2") != 0)
        LOG(_T("TCP tune: unrecognised marker '%s', assuming tier2"), shown);

    LOG(_T("TCP tune: marker found, content='%s' mode=%s"), shown,
        tier == 0 ? _T("off") : tier == 1 ? _T("tier1") : _T("tier2"));
    LogTcpParams();                              // record what we are changing

    HKEY key;
    LONG r = RegCreateKeyEx(HKEY_LOCAL_MACHINE, TCP_PARMS_KEY, 0, NULL, 0, 0, NULL,
                            &key, NULL);
    if (r != ERROR_SUCCESS) {
        LOG(_T("TCP tune: RegCreateKeyEx failed %ld"), r);
        return;
    }
    int ok = 1;
    if (tier == 0) {
        SetDword(key, _T("TcpWindowSize"), 32768, &ok);
        DelValue(key, _T("Tcp1323Opts"));
        DelValue(key, _T("GlobalMaxTcpWindowSize"));
    } else if (tier == 1) {
        SetDword(key, _T("TcpWindowSize"), 65534, &ok);
        DelValue(key, _T("Tcp1323Opts"));
        DelValue(key, _T("GlobalMaxTcpWindowSize"));
    } else {
        SetDword(key, _T("TcpWindowSize"), 262144, &ok);
        SetDword(key, _T("GlobalMaxTcpWindowSize"), 262144, &ok);
        SetDword(key, _T("Tcp1323Opts"), 1, &ok);
    }
    RegCloseKey(key);

    LOG(_T("TCP tune: %s -- REBOOT THE RADIO for this to take effect"),
        ok ? _T("written") : _T("INCOMPLETE"));
    MoveFile(marker, done);                      // one-shot
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPTSTR lpCmdLine, int)
{
    g_hInst = hInst;

    g_log = CreateFile(LOGPATH, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_log != INVALID_HANDLE_VALUE) {
        g_logPathIsStorage = 1;
    } else {
        // If the storage-card directory is absent, write directly to \MD.
        g_log = CreateFile(DESTPATH, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
        g_logPathIsStorage = 0;
    }

    // Register with CmnDll before the main window exists so AppLink can find
    // us as soon as it starts sending lifecycle messages.
    IpcInit(lpCmdLine);

    // Purely diagnostic: shows up in vncview.log before the first connection.
    {
        TCHAR exe[MAX_PATH];
        exe[0] = 0;
        GetModuleFileName(NULL, exe, MAX_PATH);
        LOG(_T("exe path: '%s'"), exe);
    }
    LogTcpParams();
    ApplyTcpTuning();

    WNDCLASS wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = _T("VncView");
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClass(&wc);

    // WS_POPUP gives the 800x480 DIB an exact 800x480 client area with no
    // caption or frame. WS_CLIPCHILDREN prevents framebuffer redraws from
    // painting over the Exit control.
    DWORD style = WS_POPUP | WS_CLIPCHILDREN;

    g_hwnd = CreateWindow(_T("VncView"), _T("VNC viewer"), style,
                          0, 0, FBW, FBH,
                          NULL, NULL, hInst, NULL);
    if (!g_hwnd) return 1;

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // Also covers quit paths that never reach WM_DESTROY (no-op if already sent).
    IpcNotifyDisconnected();

    g_run = 0;
    if (g_hThread) {
        WaitForSingleObject(g_hThread, 3000);
        CloseHandle(g_hThread);
        g_hThread = NULL;
    }

    if (g_memBM) DeleteObject(g_memBM);
    if (g_memDC) DeleteDC(g_memDC);
    if (g_fbLockReady) {
        DeleteCriticalSection(&g_fbLock);
        g_fbLockReady = 0;
    }
    if (g_log != INVALID_HANDLE_VALUE) {
        CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }

    // If the log was written to the storage card, copy it to \MD for retrieval.
    if (g_logPathIsStorage) {
        DWORD attr = GetFileAttributes(_T("\\MD"));
        if (attr != 0xFFFFFFFF && (attr & FILE_ATTRIBUTE_DIRECTORY))
            CopyFile(LOGPATH, DESTPATH, FALSE);
    }

    return 0;
}