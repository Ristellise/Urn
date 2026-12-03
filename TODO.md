# Urn Win32 API Completion Tracker (Pre-Android 100% Sweep)

Goal: Reach **0 MISSING** in `./build/urn-inspect <game_dir> --check-missing` across both 64-bit Unity (PE64) and 32-bit Visual Novel (PE32) reference suites with faithful OS/library forwarding (POSIX, SDL3, Cairo, FreeType2, FFmpeg, OpenSSL, DXVK-Native) before starting Milestone 5 (FEX-Core / Android ARM64).

Baseline snapshot $\rightarrow$ **COMPLETE (100.0% / 0 MISSING across all PE64 & PE32 reference suites):**
- **PE64 union missing:** 174 $\rightarrow$ **0**
- **PE32 union missing:** 302 $\rightarrow$ **0**

---

## Phase A — Core OS: `kernel32.dll`, `advapi32.dll`, `shlwapi.dll`, `version.dll`, `dbghelp.dll`

### A1. PE64 `kernel32.dll` (50 functions)
- [x] `CancelIo` / `CancelIoEx` / `GetOverlappedResult` (real fd/OVERLAPPED tracking)
- [x] `CreateTimerQueue` / `CreateTimerQueueTimer` / `ChangeTimerQueueTimer` / `DeleteTimerQueueTimer` (real background timer thread firing MS_ABI callbacks)
- [x] `CreateWaitableTimerA` (forward to `CreateWaitableTimerW`)
- [x] `RegisterWaitForSingleObject` / `UnregisterWait` / `UnregisterWaitEx` (real background wait thread firing MS_ABI callbacks)
- [x] `SignalObjectAndWait` (atomic signal + wait on sync objects)
- [x] `CreateToolhelp32Snapshot` / `Thread32First` / `Thread32Next` (enumerate `/proc/self/task`)
- [x] `OpenThread` / `OpenEventA` / `OpenFileMappingW`
- [x] `K32GetModuleBaseNameW` / `K32GetProcessImageFileNameW` / `K32GetProcessMemoryInfo` (PE module map + `/proc/self/statm`)
- [x] `ReadProcessMemory` / `GetProcessId` / `GetExitCodeProcess`
- [x] `GetSystemPowerStatus` (`SDL_GetPowerInfo`)
- [x] `GetLogicalProcessorInformation` (POSIX `sysconf` + `/sys/devices/system/cpu`)
- [x] `GetComputerNameW` (`gethostname`)
- [x] `GetLogicalDrives` / `GetDriveTypeW` / `DeleteVolumeMountPointW`
- [x] `ExpandEnvironmentStringsW` / `GetEnvironmentVariableA` / `GetCurrentDirectoryA` / `GetSystemDirectoryA` / `GetStartupInfoA`
- [x] `GetFileAttributesA` / `SetFileAttributesW` / `SetFileTime` (`futimens`) / `GetTempFileNameW`
- [x] `EnumSystemLocalesW` / `GetVersionExW` / `HeapQueryInformation`
- [x] `GlobalLock` / `GlobalUnlock`
- [x] `PeekNamedPipe` (`ioctl(FIONREAD)` / `poll`) / `ReadConsoleW` / `GetConsoleCP` / `SetConsoleCtrlHandler`
- [x] `DebugBreak` / `RtlUnwind`

### A2. PE64 `advapi32.dll`, `shlwapi.dll`, `version.dll`, `dbghelp.dll` (8 functions)
- [x] `advapi32.dll`: `GetSidSubAuthority`
- [x] `shlwapi.dll`: `PathCanonicalizeW`, `SHDeleteKeyW`
- [x] `version.dll`: `GetFileVersionInfoSizeA`, `GetFileVersionInfoA`, `VerQueryValueA` (PE `.rsrc` `RT_VERSION`)
- [x] `dbghelp.dll`: `SymInitialize`, `SymFromAddr` (PE export + `dladdr` symbol lookup)

### A3. PE32 `kernel32.dll`, `advapi32.dll`, `dbghelp.dll` (57 functions)
- [x] `advapi32.dll` (9): `RegCreateKeyExW`, `RegSetValueExW`, `RegDeleteKeyW`, `RegDeleteValueW`, `RegEnumKeyExW`, `RegQueryInfoKeyW`, `InitializeSecurityDescriptor`, `SetSecurityDescriptorDacl`, `SystemFunction036` (forward to 64-bit registry + `getrandom`)
- [x] `dbghelp.dll` (1): `MiniDumpWriteDump` (write real MDMP header/streams to file handle)
- [x] `kernel32.dll` (47):
  - [x] `AttachConsole`, `FreeConsole`, `GenerateConsoleCtrlEvent`, `SetConsoleCtrlHandler`, `SetConsoleTitleW`, `ReadConsoleW`, `WriteConsoleA`, `WriteConsoleW`
  - [x] `CreatePipe` (`pipe2`), `PeekNamedPipe` (`FIONREAD`/`poll`)
  - [x] `CreateProcessW` (`posix_spawn`/`fork+exec`), `GetExitCodeProcess`, `GetExitCodeThread`, `GetProcessId`, `FatalAppExitA`
  - [x] `FindFirstFileExA`, `FindFirstFileExW`, `FindNextFileA`, `SearchPathW`, `SetFileAttributesW`, `DeviceIoControl`
  - [x] `ExpandEnvironmentStringsW`, `GetEnvironmentVariableA`, `SetEnvironmentVariableA`, `EnumSystemLocalesA`, `EnumSystemLocalesW`, `IsValidLocale`, `GetSystemDefaultUILanguage`
  - [x] `LoadLibraryExA`, `FreeLibraryAndExitThread`, `FlushInstructionCache`
  - [x] `MapViewOfFileEx`, `VirtualQuery`, `GlobalSize`, `HeapWalk`, `IsBadCodePtr`, `IsBadWritePtr`, `GlobalAddAtomA`
  - [x] `OpenMutexW`, `WaitForSingleObjectEx`, `SleepConditionVariableCS`, `TryAcquireSRWLockExclusive`, `SetProcessAffinityMask`, `SetThreadIdealProcessor`
  - [x] `lstrcmpW`, `lstrcmpiW`, `lstrlenW`

---

## Phase B — Windowing, Clipboard, Dialogs, Menus, Shell & IMM (`user32.dll`, `shell32.dll`, `comdlg32.dll`, `imm32.dll`)

### B1. PE64 `user32.dll`, `shell32.dll`, `imm32.dll` (35 functions)
- [x] Clipboard (`SDL_GetClipboardText`/`SDL_SetClipboardText` + `HGLOBAL` UTF-16/ANSI): `OpenClipboard`, `CloseClipboard`, `EmptyClipboard`, `IsClipboardFormatAvailable`, `GetClipboardData`, `SetClipboardData`
- [x] Rect & geometry: `CopyRect`, `OffsetRect`, `PtInRect`, `ValidateRect`
- [x] Cursors/Icons/Focus/Desktop/Messages: `DestroyCursor`, `DestroyIcon`, `AllowSetForegroundWindow`, `DragDetect`, `EnumWindows`, `GetCaretBlinkTime`, `GetKeyNameTextW`, `GetKeyboardLayoutNameW`, `GetThreadDesktop`, `GetUserObjectInformationA`, `MessageBoxA`, `MsgWaitForMultipleObjects`, `RegisterClassW`, `RegisterWindowMessageA`, `SendMessageTimeoutA`
- [x] Dialogs: `DialogBoxParamW`, `EndDialog`, `SendDlgItemMessageW`, `SetDlgItemTextA`, `SetDlgItemTextW`
- [x] `shell32.dll` (1): `SHFileOperationW` (`std::filesystem` copy/move/delete/rename)
- [x] `imm32.dll` (4): `ImmAssociateContextEx`, `ImmGetConversionStatus`, `ImmNotifyIME`, `ImmSetCompositionStringW`

### B2. PE32 `user32.dll`, `shell32.dll`, `comdlg32.dll` (80 functions)
- [x] `user32.dll` (68):
  - [x] Clipboard: `OpenClipboard`, `CloseClipboard`, `EmptyClipboard`, `IsClipboardFormatAvailable`, `GetClipboardData`, `SetClipboardData`, `GetPriorityClipboardFormat`, `RegisterClipboardFormatW`
  - [x] ANSI Window/Class/Message APIs: `RegisterClassExA`, `UnregisterClassA`, `CreateWindowExA`, `DefWindowProcA`, `GetWindowLongA`, `SetWindowLongA`, `SendMessageA`, `PeekMessageA`, `MessageBoxA`, `LoadIconA`, `MapVirtualKeyA`, `RegisterWindowMessageA`, `PostThreadMessageA`, `PostThreadMessageW`
  - [x] Window hierarchy & properties: `FindWindowExW`, `EnumChildWindows`, `EnumThreadWindows`, `IsChild`, `SetParent`, `GetWindowTextLengthW`, `GetPropA`, `SetPropA`, `LockWindowUpdate`, `InvalidateRgn`, `FillRect`, `GetQueueStatus`, `GetMessageExtraInfo`
  - [x] Display/Device/Hotkeys/Cursor/Icon/Caret/Scroll/Menu: `ChangeDisplaySettingsW`, `EnumDisplaySettingsExW`, `RegisterDeviceNotificationW`, `UnregisterDeviceNotification`, `RegisterHotKey`, `UnregisterHotKey`, `CreateIconIndirect`, `DestroyIcon`, `GetCursor`, `LoadCursorFromFileW`, `CreateCaret`, `DestroyCaret`, `SetCaretPos`, `GetScrollInfo`, `SetScrollInfo`, `GetMenuItemID`, `TrackPopupMenuEx`, `CharNextW`
  - [x] Dialog controls: `CreateDialogParamW`, `CreateDialogIndirectParamW`, `DialogBoxParamW`, `DialogBoxIndirectParamW`, `EndDialog`, `IsDialogMessageW`, `GetDialogBaseUnits`, `GetDlgCtrlID`, `GetDlgItem`, `GetDlgItemInt`, `SetDlgItemInt`, `GetDlgItemTextW`, `SetDlgItemTextW`, `SendDlgItemMessageW`, `MapDialogRect`
- [x] `shell32.dll` (9): `ShellExecuteExW`, `DragQueryFileW`, `DragFinish`, `ExtractIconW`, `DuplicateIcon`, `SHGetFileInfoW`, `SHGetMalloc`, `SHGetDesktopFolder`, `SHBrowseForFolderW` (`SDL_ShowOpenFolderDialog`)
- [x] `comdlg32.dll` (3): `GetOpenFileNameW` (`SDL_ShowOpenFileDialog`), `GetSaveFileNameW` (`SDL_ShowSaveFileDialog`), `CommDlgExtendedError`

---

## Phase C — OLE / COM Automation & URLMon (`ole32.dll`, `oleaut32.dll`, `urlmon.dll`)

### C1. PE64 `ole32.dll` & `oleaut32.dll` (19 functions)
- [x] `ole32.dll` (4): `StringFromGUID2`, `PropVariantCopy`, `CoSetProxyBlanket`, `CoCreateFreeThreadedMarshaler`
- [x] `oleaut32.dll` (15 ordinals): `ord_2` (`SysAllocString`), `ord_4` (`SysAllocStringLen`), `ord_6` (`SysFreeString`), `ord_7` (`SysStringLen`), `ord_8` (`VariantInit`), `ord_9` (`VariantClear`), `ord_12` (`VariantChangeType`), `ord_15` (`SafeArrayCreate`), `ord_16` (`SafeArrayDestroy`), `ord_17` (`SafeArrayGetDim`), `ord_19` (`SafeArrayGetUBound`), `ord_20` (`SafeArrayGetLBound`), `ord_23` (`SafeArrayAccessData`), `ord_24` (`SafeArrayUnaccessData`), `ord_77` (`SafeArrayGetVartype`)

### C2. PE32 `ole32.dll`, `oleaut32.dll`, `urlmon.dll` (29 functions)
- [x] `ole32.dll` (13): `OleInitialize`, `OleUninitialize`, `OleLockRunning`, `CoTaskMemRealloc`, `CoFreeUnusedLibraries`, `CoGetClassObject`, `CoSetProxyBlanket`, `StringFromGUID2`, `CLSIDFromString`, `CLSIDFromProgID`, `PropVariantClear`, `CreateItemMoniker`, `GetRunningObjectTable`
- [x] `oleaut32.dll` (15 ordinals): `ord_2` (`SysAllocString`), `ord_4` (`SysAllocStringLen`), `ord_6` (`SysFreeString`), `ord_7` (`SysStringLen`), `ord_8` (`VariantInit`), `ord_9` (`VariantClear`), `ord_15` (`SafeArrayCreate`), `ord_16` (`SafeArrayDestroy`), `ord_23` (`SafeArrayAccessData`), `ord_24` (`SafeArrayUnaccessData`), `ord_149` (`SysStringByteLen`), `ord_161` (`LoadTypeLib`), `ord_162` (`LoadRegTypeLib`), `ord_277` (`VarCmp`), `ord_420` (`OleLoadPicture`)
- [x] `urlmon.dll` (1): `CoInternetGetSession`

---

## Phase D — Networking, WinHTTP, Audio (WinMM), HID & OpenGL/WGL

### D1. PE64 `ws2_32.dll`, `iphlpapi.dll`, `winhttp.dll` (18 functions)
- [x] `ws2_32.dll` (12): `WSACreateEvent`, `WSACloseEvent`, `WSAResetEvent`, `WSAEventSelect`, `WSAEnumNetworkEvents`, `WSAWaitForMultipleEvents`, `WSASendDisconnect` (real POSIX `poll()` + `shutdown(SHUT_WR)`), plus legacy Winsock ordinals `ord_51` (`gethostbyaddr`), `ord_52` (`gethostbyname`), `ord_53` (`getprotobyname`), `ord_103` (`WSAAsyncGetHostByName`), `ord_108` (`WSAAsyncSelect`)
- [x] `iphlpapi.dll` (2): `GetIfEntry` (`/sys/class/net` + `if_indextoname`), `GetNetworkParams` (`/etc/resolv.conf` + `gethostname`)
- [x] `winhttp.dll` (4): `WinHttpOpen`, `WinHttpCloseHandle`, `WinHttpGetIEProxyConfigForCurrentUser`, `WinHttpGetProxyForUrl` (reads POSIX `http_proxy`/`https_proxy`/`no_proxy`)

### D2. PE64 & PE32 `winmm.dll` (22 functions)
- [x] PE64 `waveOut*` (10, backed by `SDL_AudioStream` playback): `waveOutGetNumDevs`, `waveOutGetDevCapsA`, `waveOutGetDevCapsW`, `waveOutOpen`, `waveOutClose`, `waveOutPrepareHeader`, `waveOutUnprepareHeader`, `waveOutWrite`, `waveOutReset`, `waveOutGetPosition`
- [x] PE64 `waveIn*` (10, backed by `SDL_AudioStream` recording): `waveInGetNumDevs`, `waveInGetDevCapsA`, `waveInGetDevCapsW`, `waveInOpen`, `waveInClose`, `waveInPrepareHeader`, `waveInUnprepareHeader`, `waveInAddBuffer`, `waveInStart`, `waveInReset`
- [x] PE32 multimedia timers (2): `timeSetEvent`, `timeKillEvent` (real timer thread invoking guest 32-bit callback)

### D3. PE64 `hid.dll`, `setupapi.dll`, `opengl32.dll`, `gdi32.dll` WGL (24 functions)
- [x] `hid.dll` (13) & `setupapi.dll` (2): `SetupDiEnumDeviceInfo`, `SetupDiGetDeviceInterfaceDetailW`, `HidD_GetAttributes`, `HidD_GetManufacturerString`, `HidD_GetProductString`, `HidD_GetSerialNumberString`, `HidD_GetPreparsedData`, `HidD_FreePreparsedData`, `HidP_GetCaps`, `HidP_GetButtonCaps`, `HidP_GetValueCaps`, `HidP_MaxDataListLength`, `HidP_GetData`, `HidP_SetUsages`, `HidP_SetUsageValue` (backed by Linux `/dev/hidraw*` + `SDL_Joystick`)
- [x] `gdi32.dll` (3) & `opengl32.dll` (6): `ChoosePixelFormat`, `SetPixelFormat`, `SwapBuffers`, `wglCreateContext`, `wglDeleteContext`, `wglMakeCurrent`, `wglGetCurrentContext`, `wglGetCurrentDC`, `wglGetProcAddress` (backed by `SDL_GL_*`)

---

## Phase E — PE32 Full Cairo GDI+ (`gdiplus.dll`, 118 functions)

- [x] **Matrix & World Transform (14):** `GdipCreateMatrix3`, `GdipGetMatrixElements`, `GdipSetMatrixElements`, `GdipMultiplyMatrix`, `GdipTranslateMatrix`, `GdipScaleMatrix`, `GdipRotateMatrix`, `GdipShearMatrix`, `GdipInvertMatrix`, `GdipIsMatrixInvertible`, `GdipIsMatrixIdentity`, `GdipIsMatrixEqual`, `GdipTransformMatrixPoints`, `GdipMultiplyWorldTransform`, `GdipResetWorldTransform`
- [x] **GraphicsPath & Draw/Fill (22):** `GdipStartPathFigure`, `GdipClosePathFigure`, `GdipAddPathLine`, `GdipAddPathLine2`, `GdipAddPathArc`, `GdipAddPathBezier`, `GdipAddPathBeziers`, `GdipAddPathCurve`, `GdipAddPathCurve2`, `GdipAddPathCurve3`, `GdipAddPathClosedCurve`, `GdipAddPathClosedCurve2`, `GdipAddPathEllipse`, `GdipAddPathPie`, `GdipAddPathPolygon`, `GdipAddPathRectangle`, `GdipAddPathRectangles`, `GdipAddPathPath`, `GdipAddPathString`, `GdipGetPathWorldBounds`, `GdipDrawPath`, `GdipFillPath`
- [x] **Brushes & Gradients (21):** `GdipCloneBrush`, `GdipCreateHatchBrush`, `GdipCreateTexture`, `GdipCreateTexture2`, `GdipCreateLineBrush`, `GdipCreateLineBrushFromRect`, `GdipCreateLineBrushFromRectWithAngle`, `GdipSetLineBlend`, `GdipSetLineLinearBlend`, `GdipSetLinePresetBlend`, `GdipSetLineSigmaBlend`, `GdipSetLineWrapMode`, `GdipSetLineGammaCorrection`, `GdipCreatePathGradient`, `GdipGetPathGradientPointCount`, `GdipSetPathGradientCenterColor`, `GdipSetPathGradientCenterPoint`, `GdipSetPathGradientSurroundColorsWithCount`, `GdipSetPathGradientBlend`, `GdipSetPathGradientLinearBlend`, `GdipSetPathGradientPresetBlend`, `GdipSetPathGradientSigmaBlend`, `GdipSetPathGradientFocusScales`, `GdipSetPathGradientGammaCorrection`
- [x] **Pens & Line Caps (15):** `GdipCreatePen2`, `GdipClonePen`, `GdipSetPenWidth`, `GdipSetPenMode`, `GdipSetPenLineJoin`, `GdipSetPenMiterLimit`, `GdipSetPenStartCap`, `GdipSetPenEndCap`, `GdipSetPenDashStyle`, `GdipSetPenDashOffset`, `GdipSetPenDashArray`, `GdipSetPenDashCap197819`, `GdipSetPenCompoundArray`, `GdipCreateAdjustableArrowCap`, `GdipSetAdjustableArrowCapMiddleInset`, `GdipSetPenCustomStartCap`, `GdipSetPenCustomEndCap`, `GdipDeleteCustomLineCap`
- [x] **Regions & Containers (8):** `GdipCreateRegionRectI`, `GdipCombineRegionRectI`, `GdipGetRegionBounds`, `GdipGetRegionScansCount`, `GdipGetRegionScans`, `GdipSetClipRegion`, `GdipBeginContainer2`, `GdipEndContainer`
- [x] **Text & Fonts (11):** `GdipNewInstalledFontCollection`, `GdipPrivateAddFontFile`, `GdipPrivateAddMemoryFont`, `GdipGetFontCollectionFamilyCount`, `GdipGetFontCollectionFamilyList`, `GdipCloneFontFamily`, `GdipGetFamilyName`, `GdipCloneStringFormat`, `GdipStringFormatGetGenericDefault`, `GdipSetStringFormatMeasurableCharacterRanges`, `GdipSetTextRenderingHint`, `GdipDrawString`, `GdipMeasureString`, `GdipMeasureCharacterRanges`
- [x] **Images & Codecs (15):** `GdipCloneImage`, `GdipBitmapGetPixel`, `GdipGetImageBounds`, `GdipGetImageType`, `GdipGetImageFlags`, `GdipGetImagePixelFormat`, `GdipGetImageHorizontalResolution`, `GdipGetImageVerticalResolution`, `GdipImageRotateFlip`, `GdipDrawImageRect`, `GdipDrawImagePointsRect`, `GdipLoadImageFromStream`, `GdipLoadImageFromStreamICM`, `GdipSaveImageToFile`, `GdipGetImageEncodersSize`, `GdipGetImageEncoders`, `GdipRecordMetafileStream`

---

## Phase F — PE32 Media Foundation (`mf.dll`, `mfplat.dll`, `propsys.dll`, 16 functions)

- [x] `mfplat.dll` (10): `MFStartup`, `MFShutdown`, `MFCreateAttributes`, `MFCreateAsyncResult`, `MFCreateSourceResolver`, `MFAllocateWorkQueue`, `MFUnlockWorkQueue`, `MFPutWorkItem`, `MFInvokeCallback`, `MFFrameRateToAverageTimePerFrame` (32-bit COM proxies backed by FFmpeg + worker thread pool)
- [x] `mf.dll` (5): `MFCreateMediaSession`, `MFCreateTopology`, `MFCreateTopologyNode`, `MFCreateAudioRendererActivate`, `MFCreateVideoRendererActivate`
- [x] `propsys.dll` (1): `PropVariantToDouble`
