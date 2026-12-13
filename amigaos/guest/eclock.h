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
static struct TimeRequest *ec_tr;
static struct MsgPort *ec_mp;
static int ec_failed; /* the timer could not be opened: 0 from now on */

static double eclock_now(void)
{
    struct TimeRequest *tr = ec_tr;
    if (!ec_ITimer) {
        if (ec_failed) {
            return 0;
        }
        ec_failed = 1;
        struct MsgPort *mp = ec_mp = IExec->AllocSysObject(ASOT_PORT, NULL);
        tr = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                       ASOIOR_ReplyPort, mp, TAG_DONE);
        ec_tr = tr;
        if (!tr || IExec->OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)tr, 0) != 0) {
            return 0;
        }
        ec_ITimer = (struct TimerIFace *)IExec->GetInterface((struct Library *)tr->Request.io_Device, "main", 1, NULL);
        if (!ec_ITimer) {
            return 0;
        }
        ec_failed = 0;
    }
    struct EClockVal ev;
    uint32 freq = ec_ITimer->ReadEClock(&ev);
    return ((double)ev.ev_hi * 4294967296.0 + ev.ev_lo) / freq;
}

/* gives the timer back (its port holds a signal) */
static void __attribute__((unused)) eclock_close(void)
{
    if (ec_ITimer) {
        IExec->DropInterface((struct Interface *)ec_ITimer);
        IExec->CloseDevice((struct IORequest *)ec_tr);
        ec_ITimer = NULL;
    }
    IExec->FreeSysObject(ASOT_IOREQUEST, ec_tr);
    IExec->FreeSysObject(ASOT_PORT, ec_mp);
    ec_tr = NULL;
    ec_mp = NULL;
}
