/*
 * os-win32.c
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 * Copyright (c) 2010 Red Hat, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include <windows.h>
#include <mmsystem.h>
#include "system/runstate.h"

static BOOL WINAPI qemu_ctrl_handler(DWORD type)
{
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_SIGNAL);
    /* Windows 7 kills application when the function returns.
       Sleep here to give QEMU a try for closing.
       Sleep period is 10000ms because Windows kills the program
       after 10 seconds anyway. */
    Sleep(10000);

    return TRUE;
}

static TIMECAPS mm_tc;

static void os_undo_timer_resolution(void)
{
    timeEndPeriod(mm_tc.wPeriodMin);
}

/*
 * Celeritas: Windows 11 may ignore timeBeginPeriod() for a process it
 * power-throttles, and every timed wait then takes the default timer
 * period (15.625 ms) however short it is asked to be. Opt out of that
 * (PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION with the state bit
 * clear), so the resolution requested above is kept. The call is looked
 * up at run time: QEMU builds for the Windows 8 API, and a Windows
 * without this class just fails the call, which changes nothing.
 */
typedef struct {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} CeleritasPowerThrottlingState;

#define CELERITAS_PROCESS_POWER_THROTTLING 4             /* ProcessPowerThrottling */
#define CELERITAS_POWER_THROTTLING_VERSION 1
#define CELERITAS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#define CELERITAS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4

/*
 * Windows 11 throttles a background or minimised process: a coarser timer
 * (opted out here, as QEMU's timers need it) and EcoQoS, which moves it to
 * efficiency cores at low clocks (opted out too: a guest that compiles
 * while its window is behind others keeps its speed).
 * CELERITAS_ECOQOS=1 leaves EcoQoS to Windows.
 */
static void os_keep_timer_resolution(void)
{
    typedef BOOL (WINAPI *SetProcessInformationFn)(HANDLE, int, LPVOID, DWORD);
    const char *eco = getenv("CELERITAS_ECOQOS");
    CeleritasPowerThrottlingState state = {
        .Version = CELERITAS_POWER_THROTTLING_VERSION,
        .ControlMask = CELERITAS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION |
                       (eco && *eco == '1' ? 0 : CELERITAS_POWER_THROTTLING_EXECUTION_SPEED),
        .StateMask = 0, /* controlled bits off: not throttled */
    };
    SetProcessInformationFn set_info = (SetProcessInformationFn)
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");

    if (set_info) {
        set_info(GetCurrentProcess(), CELERITAS_PROCESS_POWER_THROTTLING,
                 &state, sizeof(state));
    }
}

void os_setup_early_signal_handling(void)
{
    SetConsoleCtrlHandler(qemu_ctrl_handler, TRUE);
    timeGetDevCaps(&mm_tc, sizeof(mm_tc));
    timeBeginPeriod(mm_tc.wPeriodMin);
    os_keep_timer_resolution();
    atexit(os_undo_timer_resolution);
}

void os_set_line_buffering(void)
{
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);
}
