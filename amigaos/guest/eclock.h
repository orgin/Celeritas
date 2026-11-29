/*
 * Monotonic seconds from timer.device's E-clock, for timing on AmigaOS 4:
 * gettimeofday() follows the system clock, which can be set while a test
 * runs (the first use of timezone.library moved it by hours).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/timer.h>
#include <devices/timer.h>

static struct TimerIFace *ec_ITimer;

static double eclock_now(void)
{
    static struct TimeRequest *tr;
    if (!ec_ITimer) {
        struct MsgPort *mp = IExec->AllocSysObject(ASOT_PORT, NULL);
        tr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                       ASOIOR_ReplyPort, mp, TAG_DONE);
        if (!tr || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) != 0) {
            return 0;
        }
        ec_ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)tr->Request.io_Device, "main", 1, NULL);
    }
    struct EClockVal ev;
    uint32 freq = ec_ITimer->ReadEClock(&ev);
    return ((double)ev.ev_hi * 4294967296.0 + ev.ev_lo) / freq;
}
