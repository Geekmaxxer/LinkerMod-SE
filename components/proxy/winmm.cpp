#include "stdafx.h"

namespace {
HMODULE g_realWinmm = nullptr;
constexpr size_t kWinmmExportCount = 180;
static const char* const kWinmmExportNames[kWinmmExportCount] = {
    "CloseDriver",
    "DefDriverProc",
    "DriverCallback",
    "DrvGetModuleHandle",
    "GetDriverModuleHandle",
    "OpenDriver",
    "PlaySound",
    "PlaySoundA",
    "PlaySoundW",
    "SendDriverMessage",
    "WOWAppExit",
    "auxGetDevCapsA",
    "auxGetDevCapsW",
    "auxGetNumDevs",
    "auxGetVolume",
    "auxOutMessage",
    "auxSetVolume",
    "joyConfigChanged",
    "joyGetDevCapsA",
    "joyGetDevCapsW",
    "joyGetNumDevs",
    "joyGetPos",
    "joyGetPosEx",
    "joyGetThreshold",
    "joyReleaseCapture",
    "joySetCapture",
    "joySetThreshold",
    "mciDriverNotify",
    "mciDriverYield",
    "mciExecute",
    "mciFreeCommandResource",
    "mciGetCreatorTask",
    "mciGetDeviceIDA",
    "mciGetDeviceIDFromElementIDA",
    "mciGetDeviceIDFromElementIDW",
    "mciGetDeviceIDW",
    "mciGetDriverData",
    "mciGetErrorStringA",
    "mciGetErrorStringW",
    "mciGetYieldProc",
    "mciLoadCommandResource",
    "mciSendCommandA",
    "mciSendCommandW",
    "mciSendStringA",
    "mciSendStringW",
    "mciSetDriverData",
    "mciSetYieldProc",
    "midiConnect",
    "midiDisconnect",
    "midiInAddBuffer",
    "midiInClose",
    "midiInGetDevCapsA",
    "midiInGetDevCapsW",
    "midiInGetErrorTextA",
    "midiInGetErrorTextW",
    "midiInGetID",
    "midiInGetNumDevs",
    "midiInMessage",
    "midiInOpen",
    "midiInPrepareHeader",
    "midiInReset",
    "midiInStart",
    "midiInStop",
    "midiInUnprepareHeader",
    "midiOutCacheDrumPatches",
    "midiOutCachePatches",
    "midiOutClose",
    "midiOutGetDevCapsA",
    "midiOutGetDevCapsW",
    "midiOutGetErrorTextA",
    "midiOutGetErrorTextW",
    "midiOutGetID",
    "midiOutGetNumDevs",
    "midiOutGetVolume",
    "midiOutLongMsg",
    "midiOutMessage",
    "midiOutOpen",
    "midiOutPrepareHeader",
    "midiOutReset",
    "midiOutSetVolume",
    "midiOutShortMsg",
    "midiOutUnprepareHeader",
    "midiStreamClose",
    "midiStreamOpen",
    "midiStreamOut",
    "midiStreamPause",
    "midiStreamPosition",
    "midiStreamProperty",
    "midiStreamRestart",
    "midiStreamStop",
    "mixerClose",
    "mixerGetControlDetailsA",
    "mixerGetControlDetailsW",
    "mixerGetDevCapsA",
    "mixerGetDevCapsW",
    "mixerGetID",
    "mixerGetLineControlsA",
    "mixerGetLineControlsW",
    "mixerGetLineInfoA",
    "mixerGetLineInfoW",
    "mixerGetNumDevs",
    "mixerMessage",
    "mixerOpen",
    "mixerSetControlDetails",
    "mmDrvInstall",
    "mmGetCurrentTask",
    "mmTaskBlock",
    "mmTaskCreate",
    "mmTaskSignal",
    "mmTaskYield",
    "mmioAdvance",
    "mmioAscend",
    "mmioClose",
    "mmioCreateChunk",
    "mmioDescend",
    "mmioFlush",
    "mmioGetInfo",
    "mmioInstallIOProcA",
    "mmioInstallIOProcW",
    "mmioOpenA",
    "mmioOpenW",
    "mmioRead",
    "mmioRenameA",
    "mmioRenameW",
    "mmioSeek",
    "mmioSendMessage",
    "mmioSetBuffer",
    "mmioSetInfo",
    "mmioStringToFOURCCA",
    "mmioStringToFOURCCW",
    "mmioWrite",
    "mmsystemGetVersion",
    "sndPlaySoundA",
    "sndPlaySoundW",
    "timeBeginPeriod",
    "timeEndPeriod",
    "timeGetDevCaps",
    "timeGetSystemTime",
    "timeGetTime",
    "timeKillEvent",
    "timeSetEvent",
    "waveInAddBuffer",
    "waveInClose",
    "waveInGetDevCapsA",
    "waveInGetDevCapsW",
    "waveInGetErrorTextA",
    "waveInGetErrorTextW",
    "waveInGetID",
    "waveInGetNumDevs",
    "waveInGetPosition",
    "waveInMessage",
    "waveInOpen",
    "waveInPrepareHeader",
    "waveInReset",
    "waveInStart",
    "waveInStop",
    "waveInUnprepareHeader",
    "waveOutBreakLoop",
    "waveOutClose",
    "waveOutGetDevCapsA",
    "waveOutGetDevCapsW",
    "waveOutGetErrorTextA",
    "waveOutGetErrorTextW",
    "waveOutGetID",
    "waveOutGetNumDevs",
    "waveOutGetPitch",
    "waveOutGetPlaybackRate",
    "waveOutGetPosition",
    "waveOutGetVolume",
    "waveOutMessage",
    "waveOutOpen",
    "waveOutPause",
    "waveOutPrepareHeader",
    "waveOutReset",
    "waveOutRestart",
    "waveOutSetPitch",
    "waveOutSetPlaybackRate",
    "waveOutSetVolume",
    "waveOutUnprepareHeader",
    "waveOutWrite",
};
static DWORD WINAPI WinmmMissingExportStub() { return 0; }
} // namespace

extern "C" FARPROC g_lmse_winmm_procs[kWinmmExportCount] = {};

bool WinmmProxy_Init()
{
    for (size_t i = 0; i < kWinmmExportCount; ++i)
        g_lmse_winmm_procs[i] = reinterpret_cast<FARPROC>(&WinmmMissingExportStub);

    char sysDir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryA(sysDir, static_cast<UINT>(sizeof(sysDir)));
    if (len == 0 || len >= sizeof(sysDir))
        return false;

    char dllPath[MAX_PATH * 2]{};
    sprintf_s(dllPath, "%s\\winmm.dll", sysDir);
    g_realWinmm = LoadLibraryA(dllPath);
    if (!g_realWinmm)
        return false;

    for (size_t i = 0; i < kWinmmExportCount; ++i)
    {
        FARPROC fn = GetProcAddress(g_realWinmm, kWinmmExportNames[i]);
        if (fn)
            g_lmse_winmm_procs[i] = fn;
    }
    return true;
}

void WinmmProxy_Shutdown(bool process_terminating)
{
    if (!process_terminating && g_realWinmm)
    {
        FreeLibrary(g_realWinmm);
        g_realWinmm = nullptr;
    }
}

#ifdef _M_IX86
#define DEFINE_WINMM_THUNK(idx, sym) \
    extern "C" __declspec(naked) void _lmse_winmm_##sym() { \
        __asm { jmp dword ptr [g_lmse_winmm_procs + (idx) * 4] } \
    }
DEFINE_WINMM_THUNK(0, CloseDriver)
DEFINE_WINMM_THUNK(1, DefDriverProc)
DEFINE_WINMM_THUNK(2, DriverCallback)
DEFINE_WINMM_THUNK(3, DrvGetModuleHandle)
DEFINE_WINMM_THUNK(4, GetDriverModuleHandle)
DEFINE_WINMM_THUNK(5, OpenDriver)
DEFINE_WINMM_THUNK(6, PlaySound)
DEFINE_WINMM_THUNK(7, PlaySoundA)
DEFINE_WINMM_THUNK(8, PlaySoundW)
DEFINE_WINMM_THUNK(9, SendDriverMessage)
DEFINE_WINMM_THUNK(10, WOWAppExit)
DEFINE_WINMM_THUNK(11, auxGetDevCapsA)
DEFINE_WINMM_THUNK(12, auxGetDevCapsW)
DEFINE_WINMM_THUNK(13, auxGetNumDevs)
DEFINE_WINMM_THUNK(14, auxGetVolume)
DEFINE_WINMM_THUNK(15, auxOutMessage)
DEFINE_WINMM_THUNK(16, auxSetVolume)
DEFINE_WINMM_THUNK(17, joyConfigChanged)
DEFINE_WINMM_THUNK(18, joyGetDevCapsA)
DEFINE_WINMM_THUNK(19, joyGetDevCapsW)
DEFINE_WINMM_THUNK(20, joyGetNumDevs)
DEFINE_WINMM_THUNK(21, joyGetPos)
DEFINE_WINMM_THUNK(22, joyGetPosEx)
DEFINE_WINMM_THUNK(23, joyGetThreshold)
DEFINE_WINMM_THUNK(24, joyReleaseCapture)
DEFINE_WINMM_THUNK(25, joySetCapture)
DEFINE_WINMM_THUNK(26, joySetThreshold)
DEFINE_WINMM_THUNK(27, mciDriverNotify)
DEFINE_WINMM_THUNK(28, mciDriverYield)
DEFINE_WINMM_THUNK(29, mciExecute)
DEFINE_WINMM_THUNK(30, mciFreeCommandResource)
DEFINE_WINMM_THUNK(31, mciGetCreatorTask)
DEFINE_WINMM_THUNK(32, mciGetDeviceIDA)
DEFINE_WINMM_THUNK(33, mciGetDeviceIDFromElementIDA)
DEFINE_WINMM_THUNK(34, mciGetDeviceIDFromElementIDW)
DEFINE_WINMM_THUNK(35, mciGetDeviceIDW)
DEFINE_WINMM_THUNK(36, mciGetDriverData)
DEFINE_WINMM_THUNK(37, mciGetErrorStringA)
DEFINE_WINMM_THUNK(38, mciGetErrorStringW)
DEFINE_WINMM_THUNK(39, mciGetYieldProc)
DEFINE_WINMM_THUNK(40, mciLoadCommandResource)
DEFINE_WINMM_THUNK(41, mciSendCommandA)
DEFINE_WINMM_THUNK(42, mciSendCommandW)
DEFINE_WINMM_THUNK(43, mciSendStringA)
DEFINE_WINMM_THUNK(44, mciSendStringW)
DEFINE_WINMM_THUNK(45, mciSetDriverData)
DEFINE_WINMM_THUNK(46, mciSetYieldProc)
DEFINE_WINMM_THUNK(47, midiConnect)
DEFINE_WINMM_THUNK(48, midiDisconnect)
DEFINE_WINMM_THUNK(49, midiInAddBuffer)
DEFINE_WINMM_THUNK(50, midiInClose)
DEFINE_WINMM_THUNK(51, midiInGetDevCapsA)
DEFINE_WINMM_THUNK(52, midiInGetDevCapsW)
DEFINE_WINMM_THUNK(53, midiInGetErrorTextA)
DEFINE_WINMM_THUNK(54, midiInGetErrorTextW)
DEFINE_WINMM_THUNK(55, midiInGetID)
DEFINE_WINMM_THUNK(56, midiInGetNumDevs)
DEFINE_WINMM_THUNK(57, midiInMessage)
DEFINE_WINMM_THUNK(58, midiInOpen)
DEFINE_WINMM_THUNK(59, midiInPrepareHeader)
DEFINE_WINMM_THUNK(60, midiInReset)
DEFINE_WINMM_THUNK(61, midiInStart)
DEFINE_WINMM_THUNK(62, midiInStop)
DEFINE_WINMM_THUNK(63, midiInUnprepareHeader)
DEFINE_WINMM_THUNK(64, midiOutCacheDrumPatches)
DEFINE_WINMM_THUNK(65, midiOutCachePatches)
DEFINE_WINMM_THUNK(66, midiOutClose)
DEFINE_WINMM_THUNK(67, midiOutGetDevCapsA)
DEFINE_WINMM_THUNK(68, midiOutGetDevCapsW)
DEFINE_WINMM_THUNK(69, midiOutGetErrorTextA)
DEFINE_WINMM_THUNK(70, midiOutGetErrorTextW)
DEFINE_WINMM_THUNK(71, midiOutGetID)
DEFINE_WINMM_THUNK(72, midiOutGetNumDevs)
DEFINE_WINMM_THUNK(73, midiOutGetVolume)
DEFINE_WINMM_THUNK(74, midiOutLongMsg)
DEFINE_WINMM_THUNK(75, midiOutMessage)
DEFINE_WINMM_THUNK(76, midiOutOpen)
DEFINE_WINMM_THUNK(77, midiOutPrepareHeader)
DEFINE_WINMM_THUNK(78, midiOutReset)
DEFINE_WINMM_THUNK(79, midiOutSetVolume)
DEFINE_WINMM_THUNK(80, midiOutShortMsg)
DEFINE_WINMM_THUNK(81, midiOutUnprepareHeader)
DEFINE_WINMM_THUNK(82, midiStreamClose)
DEFINE_WINMM_THUNK(83, midiStreamOpen)
DEFINE_WINMM_THUNK(84, midiStreamOut)
DEFINE_WINMM_THUNK(85, midiStreamPause)
DEFINE_WINMM_THUNK(86, midiStreamPosition)
DEFINE_WINMM_THUNK(87, midiStreamProperty)
DEFINE_WINMM_THUNK(88, midiStreamRestart)
DEFINE_WINMM_THUNK(89, midiStreamStop)
DEFINE_WINMM_THUNK(90, mixerClose)
DEFINE_WINMM_THUNK(91, mixerGetControlDetailsA)
DEFINE_WINMM_THUNK(92, mixerGetControlDetailsW)
DEFINE_WINMM_THUNK(93, mixerGetDevCapsA)
DEFINE_WINMM_THUNK(94, mixerGetDevCapsW)
DEFINE_WINMM_THUNK(95, mixerGetID)
DEFINE_WINMM_THUNK(96, mixerGetLineControlsA)
DEFINE_WINMM_THUNK(97, mixerGetLineControlsW)
DEFINE_WINMM_THUNK(98, mixerGetLineInfoA)
DEFINE_WINMM_THUNK(99, mixerGetLineInfoW)
DEFINE_WINMM_THUNK(100, mixerGetNumDevs)
DEFINE_WINMM_THUNK(101, mixerMessage)
DEFINE_WINMM_THUNK(102, mixerOpen)
DEFINE_WINMM_THUNK(103, mixerSetControlDetails)
DEFINE_WINMM_THUNK(104, mmDrvInstall)
DEFINE_WINMM_THUNK(105, mmGetCurrentTask)
DEFINE_WINMM_THUNK(106, mmTaskBlock)
DEFINE_WINMM_THUNK(107, mmTaskCreate)
DEFINE_WINMM_THUNK(108, mmTaskSignal)
DEFINE_WINMM_THUNK(109, mmTaskYield)
DEFINE_WINMM_THUNK(110, mmioAdvance)
DEFINE_WINMM_THUNK(111, mmioAscend)
DEFINE_WINMM_THUNK(112, mmioClose)
DEFINE_WINMM_THUNK(113, mmioCreateChunk)
DEFINE_WINMM_THUNK(114, mmioDescend)
DEFINE_WINMM_THUNK(115, mmioFlush)
DEFINE_WINMM_THUNK(116, mmioGetInfo)
DEFINE_WINMM_THUNK(117, mmioInstallIOProcA)
DEFINE_WINMM_THUNK(118, mmioInstallIOProcW)
DEFINE_WINMM_THUNK(119, mmioOpenA)
DEFINE_WINMM_THUNK(120, mmioOpenW)
DEFINE_WINMM_THUNK(121, mmioRead)
DEFINE_WINMM_THUNK(122, mmioRenameA)
DEFINE_WINMM_THUNK(123, mmioRenameW)
DEFINE_WINMM_THUNK(124, mmioSeek)
DEFINE_WINMM_THUNK(125, mmioSendMessage)
DEFINE_WINMM_THUNK(126, mmioSetBuffer)
DEFINE_WINMM_THUNK(127, mmioSetInfo)
DEFINE_WINMM_THUNK(128, mmioStringToFOURCCA)
DEFINE_WINMM_THUNK(129, mmioStringToFOURCCW)
DEFINE_WINMM_THUNK(130, mmioWrite)
DEFINE_WINMM_THUNK(131, mmsystemGetVersion)
DEFINE_WINMM_THUNK(132, sndPlaySoundA)
DEFINE_WINMM_THUNK(133, sndPlaySoundW)
DEFINE_WINMM_THUNK(134, timeBeginPeriod)
DEFINE_WINMM_THUNK(135, timeEndPeriod)
DEFINE_WINMM_THUNK(136, timeGetDevCaps)
DEFINE_WINMM_THUNK(137, timeGetSystemTime)
DEFINE_WINMM_THUNK(138, timeGetTime)
DEFINE_WINMM_THUNK(139, timeKillEvent)
DEFINE_WINMM_THUNK(140, timeSetEvent)
DEFINE_WINMM_THUNK(141, waveInAddBuffer)
DEFINE_WINMM_THUNK(142, waveInClose)
DEFINE_WINMM_THUNK(143, waveInGetDevCapsA)
DEFINE_WINMM_THUNK(144, waveInGetDevCapsW)
DEFINE_WINMM_THUNK(145, waveInGetErrorTextA)
DEFINE_WINMM_THUNK(146, waveInGetErrorTextW)
DEFINE_WINMM_THUNK(147, waveInGetID)
DEFINE_WINMM_THUNK(148, waveInGetNumDevs)
DEFINE_WINMM_THUNK(149, waveInGetPosition)
DEFINE_WINMM_THUNK(150, waveInMessage)
DEFINE_WINMM_THUNK(151, waveInOpen)
DEFINE_WINMM_THUNK(152, waveInPrepareHeader)
DEFINE_WINMM_THUNK(153, waveInReset)
DEFINE_WINMM_THUNK(154, waveInStart)
DEFINE_WINMM_THUNK(155, waveInStop)
DEFINE_WINMM_THUNK(156, waveInUnprepareHeader)
DEFINE_WINMM_THUNK(157, waveOutBreakLoop)
DEFINE_WINMM_THUNK(158, waveOutClose)
DEFINE_WINMM_THUNK(159, waveOutGetDevCapsA)
DEFINE_WINMM_THUNK(160, waveOutGetDevCapsW)
DEFINE_WINMM_THUNK(161, waveOutGetErrorTextA)
DEFINE_WINMM_THUNK(162, waveOutGetErrorTextW)
DEFINE_WINMM_THUNK(163, waveOutGetID)
DEFINE_WINMM_THUNK(164, waveOutGetNumDevs)
DEFINE_WINMM_THUNK(165, waveOutGetPitch)
DEFINE_WINMM_THUNK(166, waveOutGetPlaybackRate)
DEFINE_WINMM_THUNK(167, waveOutGetPosition)
DEFINE_WINMM_THUNK(168, waveOutGetVolume)
DEFINE_WINMM_THUNK(169, waveOutMessage)
DEFINE_WINMM_THUNK(170, waveOutOpen)
DEFINE_WINMM_THUNK(171, waveOutPause)
DEFINE_WINMM_THUNK(172, waveOutPrepareHeader)
DEFINE_WINMM_THUNK(173, waveOutReset)
DEFINE_WINMM_THUNK(174, waveOutRestart)
DEFINE_WINMM_THUNK(175, waveOutSetPitch)
DEFINE_WINMM_THUNK(176, waveOutSetPlaybackRate)
DEFINE_WINMM_THUNK(177, waveOutSetVolume)
DEFINE_WINMM_THUNK(178, waveOutUnprepareHeader)
DEFINE_WINMM_THUNK(179, waveOutWrite)
#endif
