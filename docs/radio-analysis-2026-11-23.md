# Radio Dump Analysis — Handoff

**Date:** 2026-11-23
**Scope:** Read-only analysis of `Z:\car radio dump` (full filesystem pull of the 2016 Chevy Sonic head unit). Nothing in `Z:` was modified; all working copies were made to `C:\Users\Alex\AppData\Local\Temp\opencode\radio-dump\`.

This document **complements** the 2026-11-23 project handoff (MirrorLink-Pi / AA). It does not supersede it. Sections: what the dump is, the network findings (the actionable part), the stock MirrorLink findings, the audio-path findings, and revised next steps.

---

## 1. What the dump is

Stock, pre-modification radio image:

- `AppPdr.exe` is 448,000 bytes — the **original Pandora app**, not our 83,968-byte `vncview.exe`. No `vncview` anywhere in the dump.
- `NK.bin` — the full Windows CE 6.0 OS image, 23,383,327 bytes, dated **2015-09-07**. Standard `B000FF` bin format. Strings in it are largely readable (uncompressed regions include export tables, format strings, and the ROM default registry).
- `Temp\nor_image_ver_info.bin` = ASCII `2015.06.15 10:22:01`.
- Directory map: `Storage Card\` (NK.bin, fonts, `system\` = all App*/Mgr* binaries + maps + ClientAppInfo.bin), `NORDATA\` and `Data\` (NOR config: `bt_services.txt`, `iap_protocols.txt`, `SettingFile`, `nvdat.bin`, per-mgr subdirs), `Storage Card2\` (`Backup Data` = a mirror of NORDATA; `MicomUpdate\42538168.AA` = body-computer firmware), `Windows\` (stock CE files + `USBPhyOn.lnk`), `Storage Card\system\MgrHf\hf_setting.txt` (`111 000 000 1`), AppGogo (BringGo nav) resources.
- **Empty/unavailable:** `profiles\default`, `Recycled`, `Application Data` — no live registry hives and no deleted-file remnants in the pull. `manifest.txt` (1,054,268 bytes) repeatedly failed with "unexpected network error" over the share (both PowerShell and cmd); NK.bin also failed once, then copied via `cmd /c copy /b` on retry. Share reads are slow; remote greps time out — copy locally, analyze locally.
- `Storage Card\system\pdr.py` and `ml_.py` are prior RE helper scripts (PE `.rdata` string dumper, export lister) left in the dump — not radio code.

### Share quirks to remember

- Recursive listings over `Z:` can take >2 min; single-file copies of a few hundred KB take ~0.2–1 s. Do bulk analysis on local copies.
- If `Copy-Item` throws "unexpected network error" on a big file, retry with `cmd /c copy /b`.

---

## 2. Network findings (the actionable part)

### 2.1 The 64 KB cap is explained — and it is not a guess

Decoded the ROM's registry-init blob inside NK.bin. Record format (verified against known-good records):

```
[u16 reclen][u16 rtype: 1=key, 2=value][u16 valtype: 4=DWORD][u16 namelen]
[u16 datalen][name: UTF-16LE, namelen chars incl. NUL][data: datalen bytes]
reclen == 10 + 2*namelen   (data bytes follow the name)
```

Verified records (byte offsets in NK.bin):

| Offset | Key | Name | Value |
|---|---|---|---|
| `0x15ACCF5` | `Comm\Tcpip\Parms` | `EnableDHCP` | 1 |
| `0x15ACD19` | `Comm\Tcpip\Parms` | **`TcpWindowSize`** | **32768 (0x8000)** |
| `0x15ACD43` | `Comm\Tcpip\Parms` | `IpEnableRouter` | 1 |

**`TcpWindowSize = 32768` is the ROM default.** This exactly explains the measured `snd_wnd: 33580` in `ss -tin`, and the arithmetic closes: `32768 ÷ 18.7 ms ≈ 1.75 MB/s` ≈ the measured 1.88–1.98 MB/s. The viewer's 256 KB `SO_RCVBUF` is clamped to the 32 KB stack default. The window is the entire bottleneck story.

### 2.2 The stack consumes the RFC 1323 knob set — the fix is real

`tcpstk.dll`'s UTF-16 string table (NK.bin ≈ `0x723A00–0x725600`) lists every value name it reads. Relevant subset:

```
Tcp1323Opts   TcpWindowSize   GlobalMaxTcpWindowSize   SackOpts
TcpMaxDupAcks TcpMaxDataRetransmissions   TcpMaxConnectRetransmissions
EnablePMTUDiscovery   EnablePMTUBHDetect   KeepAliveTime   KeepAliveInterval
TcpACKFrequency   TcpDelAckTicks   TcpInitialRTT      ← per-interface delayed-ACK tuning
EnhanceTCPSend   AttemptFastPath   SendThreadWakeupInterval   NoIdleIfAdapter/Connected
```

Also present in the image: `TcpIp6.dll`, `ping`, `route`, `netstat`, `ipconfig`, `tracert`, `ndisconfig.exe`, `iphlpapi.dll`, DHCP client+server, IPNAT, PPP, WZC (WiFi config).

**`Tcp1323Opts` is absent from the ROM default hive** → stack default applies → scaling off, exactly matching the missing `wscale` field in `ss -tin`.

### 2.3 The per-adapter registry path is `Comm\JNETDEV1\Parms\TCPIP`

`AppTm.exe` reads `DhcpIPAddress` from `Comm\JNETDEV1\Parms\TCPIP` (error strings: `"%s\DhcpIPAddress key dose not exist"` — sic). **JNETDEV1 is the Jungo USBware NCM host adapter** — the radio's USB host stack is Jungo `USBware.dll`/`USBware2.dll` + `veim.dll` (virtual ethernet miniport). A second key, `Comm\WFIL\NDCUFMP2\Parms\TCPIP`, is the WiFi variant.

⇒ Per-interface `TcpACKFrequency` / `TcpDelAckTicks` / `TcpInitialRTT` go **there**, not just under global Parms.

### 2.4 The two-tier fix (no Pi-side quality loss, no protocol change)

| Tier | Registry change (then reboot) | Window | Throughput | fps @ 800×480 RGB565 |
|---|---|---|---|---|
| 0 (today) | — | 32 KB | ~1.9 MB/s | ~2.5 |
| 1 | `TcpWindowSize = 65534` (64 KB, no scaling needed) | 64 KB | ~3.5 MB/s | ~4.5 |
| 2 | `Tcp1323Opts = 1` **+** `TcpWindowSize = 262144` + `GlobalMaxTcpWindowSize = 262144` | 256 KB | ~14 MB/s @ 18.7 ms RTT | ~18 |

Order of operations:

1. **Ping probe first** (unchanged from handoff §6.1): `ping -c 20 -i 0.2 192.168.7.44` + `cat /sys/class/udc/*/current_speed`. Ping ≈ 1 ms → RTT is CE ACK behavior (see step 4). Ping ≈ 14 ms → link latency (gadget/PHY) dominates; fix that before expecting Tier-2 numbers.
2. **Read-only probe:** debug build of `vncview.exe` that dumps `HKLM\Comm\Tcpip\Parms` and `HKLM\Comm\JNETDEV1\Parms\TCPIP` into its existing UTF-16 log at startup. Zero new machinery, confirms current values before writing anything.
3. **Apply Tier 2** (or Tier 1 if cautious), reboot, verify from the Pi: `ss -tin` should show a `wscale:` field and `snd_wnd` in the hundreds of KB. Viewer PERF lines: bytes/update unchanged, effective rate way up.
4. **If RTT stays ~18 ms with ping ≈ 1 ms:** `TcpACKFrequency = 1`, `TcpDelAckTicks = 0` on `Comm\JNETDEV1\Parms\TCPIP` — CE's delayed-ACK timer is the prime remaining RTT suspect on a clean USB link.

**Persistence caveat:** CE registry may not survive a full power cycle on this unit (untested). If values reset, a boot-time app must re-apply them; note `Tcp1323Opts` is read at stack init, so worst case the fix needs one extra boot cycle. Verify persistence after the first cold start.

### 2.5 Ruled out / cautions

- **Do not switch the Pi gadget to RNDIS or ECM expecting radio support.** The radio's host driver is Jungo's NCM class driver; no RNDIS host module exists in the image. Stay on NCM.
- No NK.bin repack is required for the window fix — live registry overrides ROM defaults. (The decoded record format above makes an NK.bin repack *possible* if ever needed.)
- Registry writes are a deliberate change: log original values, reboot required, be ready to revert.

---

## 3. Stock MirrorLink — architecture and the cert question

### 3.1 AppTm.exe is a complete Terminal Mode client

- Accepts **`-a%s:%d -i%d -d%d -l%d -u%d`** and **`-terminalmode %s:%d -i%d -d%d -l%d -r%d -p%d -b%d`** — i.e. the stock client takes an **arbitrary server `ip:port`** on its command line.
- Gets its own IP via DHCP on the NCM link (reads `DhcpIPAddress`, §2.3), then runs UPnP discovery. Strings: `UPnP Message : Complete Discover Step`, `UPnPProcessTransportURI`, `IP = %s, Port = %s`, `VNC is running. so show VNC display(%d : 0x%x)`, `CAppTmMainDlg::OnBtnVNCReleased`.
- **The screen protocol of stock MirrorLink is VNC.** Our `vncview.exe` reuses the radio's intended architecture with the Pi in the phone's seat. The Pi's existing `rfb` server on 192.168.7.2:5900 is exactly what the stock client would connect to.
- Launches companions: `MgrCDB.exe` ("CDB Client Launch"), `MgrDAP.exe` ("DAP Client Launch"), `StreamingPlayer.exe`, `MgrP2c.exe`. State in `\Data\AppTm\AppTmSettings.bin`, `AppTmNotiSettings.bin`, `\temp\AppTm\`.
- BT gating strings for audio: HFP/A2DP support checks per ML phone; BYOM falls back to RTP when BT audio is unsupported.

### 3.2 TMSControlPoint.dll = Terminal Mode UPnP control point

ILibSSDPClient + SOAP. Actions observed (SO `TmApplicationServer` / `TmNotificationServer` / AVTransport):

`GetSupportedApplications`, `GetApplicationList`, `LaunchApplication`, `TerminateApplication`, `GetApplicationStatus`, `GetAppCertificationStatus`, `GetApplicationCertificateInfo`, `GetCertifiedApplicationsList`, `SetAllowedApplications`, `SetClientProfile`, `GetClientProfile`, `GetMaxNumProfiles`, `GetNotification`, `InvokeNotiAction`, `Play`, `Stop`, `SetProtocolInfo`.

### 3.3 DAP direction — the handoff's cert roadblock is inverted

`MgrDAP.exe` strings: `attestationRequest`, `attestationResponse`, `deviceCertificate`, `manufacturerCertificate`, `GenerateNonce`, `quoteSignature`, `Cert_Time`. Per the ML 1.1 design (and matching the AppTm string `"DAP 1.1 support in ML server. And ML client launch DAP server."`):

- **The radio is the DAP *server* (it presents and signs). The phone — in our architecture, the Pi — is the DAP *client* and therefore the policy owner.** The Pi can pin whatever chain the radio presents, or accept the response unverified. Nothing on the radio can force the Pi to hold a CCC-issued credential.
- `ML_CERTIFICATION.dll` (exports `Read_ROOT_Cert`, `Verify_Certificate`, `GenerateTrustRoot`) is **PolarSSL**, and its embedded PEMs are **PolarSSL test material** (Test CA0 / Server 10 / Client 20 + an embedded RSA private key + HMAC self-test vectors). These are library self-test data, **not** CCC anchors. No genuine CCC root or device cert was found anywhere in the dump; the radio's real device identity (if provisioned) lives in NOR/NVRAM — location unknown.
- Consequence: if the radio presents test/test-quality credentials, strict verification against a real CCC root would fail — but the verifier is our own Pi, so this is a policy knob, not a wall. The genuinely open question is behavioral: AppTm has an explicit fallback branch — `"DAP server is not supported in ML server or DAP process is failed !!"` — and whether that fallback proceeds (ML 1.0-style) or refuses is **only resolvable on-car**.
- Candidate DAP port: the ROM registry contains a `Port = 7438` value (0x1D0E) plausibly belonging to the DAP listener.

### 3.4 AppLink internals (enriches handoff §3.3)

- Full **`AppClient_*` message-name table** (AppLink side): `Alive`, `Terminated`, `ShowAck`, `Back`, `DisplayReq`, `AuxDisplay`, `AuxDisplayByEdge`, `StreamingRequest`, `StreamingEnd`, `StreamingStopAck`, `AudioBlockingReq`, `AudioUnblockingReq`, `MuteControl`, `NavVolControl`, `PopupReq`, `PopupEnd`, `BtConnectReq`, `BtError`, `UsbError`, `AppConnSuccess`, `AppConnFailure`, `AppDisconnected`, `AppDisconnectInform`, `AppSearchResult`, `ToneSettingReq`, `UnmutedByUser`, plus vehicle-data RPCs: `AppClient_GmLanBevChargeStateReq`, `AppClient_GmLanFuelLevelReq`, `AppClient_GmLanFuelRangeCalculatedReq`, `AppClient_GmLanSpeedAngleConf`, `AppClient_GmLanVehicleSpeedConf`.
- Launch argv format on the AppLink side: `" -d%d -l%d -i%d"`. Boot trigger: `IDM_USB2_DEVICE_UPDATED` notification (confirms device-app auto-launch of the MirrorLink slot on NCM arrival).
- Phone transport classes in the map: `CNcmPhone`, `CWifiPhone`, `CBtPhone`, `CIPhone` — phone-over-NCM was a first-class citizen.
- `AppPdr.map` gives the lifecycle skeleton our viewer mimics: `ParseArg` (0x11000), `ProcAliveCheck` (0x11230), `InitInstance`, `InitAppPdr`, `MyRegisterClass`, `WinMain` (0x11640), `MsgProcessFromAppLink` / `MsgProcessFromMgrBt` / `MsgProcessFromMgrIpod`, `MyTimerProc` (the alive tick), `SelfMsgProc`, `PostSelfMsg` (all in `main.obj` / `MsgHandler.obj`).

### 3.5 Verdict on "use stock MirrorLink?"

- **Possible, and the cert wall is softer than assumed** (policy sits on the Pi side). But it buys nothing for video: the screen path is the same VNC/Raw over the same NCM link — the §5 bandwidth bottleneck is identical. Tier 2 (§2.4) fixes fps in *both* worlds.
- It would buy: stock device-app lifecycle (auto-launch on NCM, hide/resident, no `-i43` IPC shim) and, potentially, native audio (§4).
- Cost: implementing the fake ML server (SSDP + TmApplicationServer/TmNotificationServer SOAP + DAP challenge handling). `mlpi` already has `ssdp` and `dap` services from the earlier attempt — partial work exists.
- **Cheap first probe:** restore stock `AppTm.exe` in the MirrorLink slot (auto-launches on NCM presence), put the Pi in passive log-everything mode, one car session: how far does the radio get through discovery/DAP, and what does the fallback branch do? Coexists with the current setup as long as both viewers never run simultaneously.

---

## 4. Audio path finding (candidate AUX replacement)

- **`AppRTP.exe` is a working RTP audio receiver**: jrtplib-based (its error strings), fed from shared memory (`g_lpvRTPShm`, `Read_HeaderInfo`/`Read_BufData`/`Read_IndexData`), dials `ip:port` (`check and port = %d.%d.%d.%d:%d`, `CheckRTPStream`), single-instance guard, PDB path `d:\BYOM1\IP24.0.8\System\AppRTP\AppRTP\BYOM_SDK_1.0.0 (MIPSII)\Release\AppRTP.pdb`. `RTPClient.exe` is the jrtplib engine.
- **`MgrMcm.exe` is the audio source arbiter**: sources include `NCM`, `WIFI`, `IPOD`, `MYLINK BT` — `NCM: IDM_MMCM_MSYS_AUDIO_REQ_SUCC` means **MirrorLink audio already routes over the NCM USB link**. Volume tables, AUX connect status reporting, BYOM language handling.
- ⇒ The "Pi → AUX" open item has a candidate native route: have `mlpi` serve RTP the way a BYOM/MirrorLink phone does and let the stock audio chain (`MgrRTP`/`AppRTP`/`MgrMcm`) take it. Needs RE of the RTP/shm handshake — a spike, not a quick win, and it likely requires the stock MirrorLink session machinery to be alive (AppTm starts those companions).
- `MgrBt.exe` is an LG BT stack (`LGEBT_*`, `BLUE_AS_*` events; HFP/A2DP/AVRCP 1.0/1.3/PBAP); `bt_services.txt` UUIDs are its remote SDP list; `nvdat.bin` is BT-chipset NVRAM (`Au1x00 NVDAT`).

---

## 5. Misc platform facts (context, low priority)

- `ClientAppInfo.bin` re-verified: 25 records × 508 bytes, **ASCII** (not UTF-16) strings; rec 0 `AppTm.exe`/"MirrorLink" transport bits `0xF` (USB+WiFi+WiFiAP+serverApp) — the only USB-capable record; Pandora/Stitcher/TuneIn/BringGo×20/TouchTest are BT-only. Matches handoff §3.1 exactly.
- `NORDATA\AppLink\ClientAppConf.bin` (412 B): `0002 FFFF 0117 0000 0019 0000...` — version 2, state `0xFFFF`, `0x117=279`, app count 25, then 400 zero bytes (per-app state slots, all clear).
- `AppLink.map` symbols confirm every handoff address: `SelectApp` 0x273F8, `PrintAppFInfo` 0x31CAC, `TerminateAppEnd` 0x394E4, `AppClient_Terminated` 0x48870, plus `SetAppLaunchSts`, `IsAppConnected`, `LaunchAppIdx`. Object list: `CAppDB`, `CAppManager`, `CPhoneDB`, `CBtPhone`, `CNcmPhone`, `CWifiPhone`, `CIPhone`, `MyLinkMsgHandler`, `SystemMsgHandler`, `InternalEventHandler`, `mls`, `DlgAppList`, etc. `CmnDll.dll` exports the `Ipc*` family (`IpcSendMsg`, `IpcPostMsg`, `IpcGetMsg`, `IpcGetProcessName`, `IpcSetProcessHandle`, `IpcGetProcessFullName`, `IpcTest`, `GetShowLogInfo`).
- `AppMain.exe` (HMI host, 3 MB): full mode set incl. `AuxVideo`/`AuxVideoMenu` (an AUX *video* input exists in the HMI), RVC camera, OnStar, DAB/XM/iPod/MTP, diagnostics (`SysDebug`, `DevelopmentMode`, `GmLanMsgTestMode`, **"MirrorLink CTS Tool Test"** — certification test suite mode, and "MirrorLink Driving Status"). Strings reference OPEL Day/Night skins — same head-unit family as Opel/Vauxhall. Build tree `D:\BYOM1\IP24.0.8\`. **No Android Auto / CarPlay traces anywhere** (2015 firmware).
- `MgrSys.exe` (supervisor): `dev=usb` / `dev=usb2` function enums (`ERROR dev=usb, eFunction Invalid`), USB PHY ON/OFF handling (`USBPhyOn.exe`), AppLink hide state (`m_bAppLinkHide`), Siri stop-wait arbitration, OnStar audio, MICOM UART manager.
- `MgrLog.exe`: live debug control (`DbgSetDebugLevel`, `DbgSetDebugOnOff`, `IDM_CHANGE_DEBUG_LEVEL`) + MICOM calibration (EQ, chime levels, DID writes) — a lever for on-car diagnostics.
- `j_config.xml`: the radio's own media player caps (720×576@30, h264 in `CODEC_BLACKLIST`) — irrelevant to the VNC path but explains why projection always needed its own pipeline. DirectShow registry: `DisableH264 = 1`, `DisplayBpp = 12` (RGB565 panel path).
- ROM registry curios: a static default IP spelling out `192.168.55.x` (classic CE USB-gadget default, overridden at runtime), `IpEnableRouter = 1`.

---

## 6. Do-not-do list (additions to the existing one)

- Do not switch the Pi gadget to RNDIS/ECM for latency — the radio's USB host stack is Jungo USBware NCM only.
- Do not treat the PEMs in `ML_CERTIFICATION.dll` as CCC anchors (PolarSSL test material).
- Do not assume `Tcp1323Opts` requires an NK.bin repack — live registry override first.
- When writing registry: dump originals first (viewer debug build), reboot, verify `ss -tin` shows `wscale`, and check persistence across a full cold start before declaring victory.
- Keep the single-viewer rule (never `AppPdr.exe` + `AppTm.exe` viewer simultaneously) if the stock-AppTm probe is run.

## 7. Where the local copies are

`C:\Users\Alex\AppData\Local\Temp\opencode\radio-dump\` (temp — recopy if cleaned):

- `NK.bin` (23.4 MB), `system\AppLink.exe/.map`, `AppPdr.exe/.map`, `AppTm.exe/.map`, `AppMain.exe/.map`, `MgrSys.exe/.map`, `CmnDll.dll`, `ClientAppInfo.bin`, `MgrDAP.exe`, `MgrCert.exe`, `ML_CERTIFICATION.dll`, `BYOM_CERTIFICATION.dll`, `TMSControlPoint.dll`, `MgrMcm.exe`, `MgrUSB.exe`, `MgrBt.exe`, `MgrLog.exe`, `MgrVid.exe`, `RTPClient.exe`, `AppRTP.exe`, `SMILib.dll`, `LangDll.dll`, `CmnPartNumDll.dll`, `ceconfig.h`
- `NORDATA\AppLink\ClientAppConf.bin`, `NORDATA\SettingFile`, `NORDATA\nvdat.bin`, `Temp\nor_image_ver_info.bin`

Source of truth (read-only): `\\192.168.0.125\media\car radio dump\` (mirrored as `Z:\car radio dump`).

## 8. Open questions

1. Does the radio's registry persist across a full power cycle? (Determines whether the Tier-2 registry fix needs a boot-time re-apply.)
2. What does AppTm's DAP fallback branch do when the server doesn't verify — proceed or refuse? (One passive car session answers it.)
3. Is a real CCC device certificate provisioned on this unit (NOR/NVRAM/MgrCert store), or does this firmware run test credentials end to end?
4. Where does `AppRTP.exe`'s shared-memory input come from (`MgrRTP.exe`? AppTm?) and can `mlpi` produce it directly without a full MirrorLink session?
5. Content of `manifest.txt` (1 MB, unreadable over the share — likely a file list from the pull tool; low value but unresolved).

## 9. Next steps (priority order)

1. **Ping probe** on-car (§2.4 step 1) — attribute the 18.7 ms RTT.
2. **`vncview.exe` registry-dump debug build** — read-only probe of `Comm\Tcpip\Parms` + `Comm\JNETDEV1\Parms\TCPIP`, logged via the existing log path.
3. **Tier 2 registry fix** (`Tcp1323Opts=1`, `TcpWindowSize=262144`, `GlobalMaxTcpWindowSize=262144`), reboot, validate via `ss -tin` (`wscale` present, `snd_wnd` ≥ 256 KB) and viewer PERF logs. Target: ~14 MB/s ≈ 18 fps @ 800×480.
4. If RTT still high with ping ≈ 1 ms → `TcpACKFrequency=1`, `TcpDelAckTicks=0` on `Comm\JNETDEV1\Parms\TCPIP`.
5. Optional spike: stock AppTm passive-capture session (§3.5) — decides whether the native lifecycle + RTP audio route is worth building.

