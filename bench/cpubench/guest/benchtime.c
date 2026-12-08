/*
 * benchtime NAME COMMAND...: runs COMMAND and prints
 * "CPUBENCH NAME secs=S rc=N" to the console and the debug output.
 *
 * The time runs from the start of COMMAND until the command has returned
 * AND the machine has gone quiet (so programs that are started with Run,
 * like a web browser loading a page, or Workbench drawing its windows
 * after the ARexx call returned, are timed to the end of their work).
 *
 * Quiet is measured the same way on real hardware and on emulators: a
 * spinner process at priority -100 counts loop iterations in 10 ms slots.
 * It only runs when nothing else wants the CPU, so its count shows the
 * idle share. Before COMMAND starts, 1.5 s of counting gives the full
 * (idle) rate; after it, the machine is quiet once every 100 ms window
 * of QUIET seconds (default 2) reaches 80% of that rate, and the result
 * ends at the start of that quiet stretch.
 *
 * Options before NAME: QUIET=seconds (0 = no quiet wait, plain command
 * time), MAXWAIT=seconds (default 600), OUT=file (command output; default
 * NIL:), LOG=file (the result line is appended there too; default
 * T:cpubench.log: a program started with Run can take the console over, so
 * the console line may be lost).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "../../../amigaos/guest/eclock.h"

#define SLOT 0.010
#define MAXSLOTS 200000 /* 2000 s */

static volatile uint32 *hist;  /* count at the end of each slot */
static volatile int32 nslots;  /* slots written */
static volatile int stop;
static double t_base;
static struct Task *parent;
static uint32 donesig;

static void spinner(void)
{
    uint32 count = 0;
    double next = t_base + SLOT;
    while (!stop) {
        for (int k = 0; k < 2000; k++) {
            count++;
            __asm__ volatile("" ::: "memory");
        }
        double now = eclock_now();
        while (now >= next && nslots < MAXSLOTS) {
            hist[nslots++] = count;
            next += SLOT;
        }
        if (nslots >= MAXSLOTS) {
            break;
        }
    }
    IExec->Forbid();
    IExec->Signal(parent, 1UL << donesig);
}

/* iterations in the 100 ms window ending at slot e (exclusive) */
static double window_rate(int32 e)
{
    if (e < 10) {
        return 0;
    }
    return (double)(hist[e - 1] - hist[e - 11]);
}

int main(int argc, char **argv)
{
    double quiet = 2.0, maxwait = 600;
    const char *outname = "NIL:", *logname = "T:cpubench.log";
    int a = 1;
    for (; a < argc; a++) {
        if (!strncmp(argv[a], "QUIET=", 6)) {
            quiet = atof(argv[a] + 6);
        } else if (!strncmp(argv[a], "MAXWAIT=", 8)) {
            maxwait = atof(argv[a] + 8);
        } else if (!strncmp(argv[a], "LOG=", 4)) {
            logname = argv[a] + 4;
        } else if (!strncmp(argv[a], "OUT=", 4)) {
            outname = argv[a] + 4;
        } else {
            break;
        }
    }
    if (argc - a < 2) {
        printf("usage: benchtime [QUIET=s] [MAXWAIT=s] [OUT=file] [LOG=file] NAME COMMAND...\n");
        return 20;
    }
    const char *name = argv[a++];
    char cmd[2048] = "";
    for (; a < argc; a++) {
        if (strlen(cmd) + strlen(argv[a]) + 4 >= sizeof cmd) {
            break;
        }
        if (cmd[0]) {
            strcat(cmd, " ");
        }
        if (strchr(argv[a], ' ')) {
            strcat(cmd, "\"");
            strcat(cmd, argv[a]);
            strcat(cmd, "\"");
        } else {
            strcat(cmd, argv[a]);
        }
    }

    hist = IExec->AllocVecTags(MAXSLOTS * sizeof(uint32), AVT_ClearWithValue, 0, TAG_DONE);
    int8 sig = IExec->AllocSignal(-1);
    if (!hist || sig < 0) {
        printf("benchtime: no memory\n");
        return 20;
    }
    donesig = sig;
    parent = IExec->FindTask(NULL);
    eclock_now();
    double full = 0;
    struct Process *sp = NULL;
    if (quiet > 0) {
        t_base = eclock_now();
        sp = IDOS->CreateNewProcTags(NP_Entry, spinner, NP_Name, "benchtime spinner", NP_Priority, -100,
                                     NP_Child, FALSE, TAG_DONE);
        if (!sp) {
            printf("benchtime: no spinner process\n");
            return 20;
        }
        IDOS->Delay(75); /* 1.5 s */
        int32 n = nslots;
        for (int32 e = 20; e <= n; e++) { /* the first 100 ms: start-up */
            double r = window_rate(e);
            if (r > full) {
                full = r;
            }
        }
    }

    BPTR out = IDOS->Open(outname, MODE_NEWFILE);
    if (!out) {
        out = IDOS->Open("NIL:", MODE_NEWFILE);
    }
    double t0 = eclock_now();
    int32 s0 = (int32)((t0 - t_base) / SLOT);
    int32 rc = IDOS->SystemTags(cmd, SYS_Input, 0, SYS_Output, out, SYS_Error, 0, NP_StackSize, 2000000,
                                TAG_DONE);
    double t1 = eclock_now();
    IDOS->Close(out);
    double end = t1;
    int timedout = 0;

    if (quiet > 0) {
        int32 need = (int32)(quiet / SLOT + 0.5);
        for (;;) {
            IDOS->Delay(5);
            int32 n = nslots;
            /* the quiet stretch that ends at the newest slot */
            int32 e = n;
            while (e > s0 + 10 && window_rate(e) >= 0.8 * full) {
                e--;
            }
            /* e = last loud window end; quiet from slot e on */
            if (n - e >= need) {
                double tq = t_base + e * SLOT;
                end = tq > t1 ? tq : t1;
                break;
            }
            if (eclock_now() - t0 > maxwait || n >= MAXSLOTS) {
                end = eclock_now();
                timedout = 1;
                break;
            }
        }
        stop = 1;
        IExec->Wait(1UL << donesig);
    }

    char line[300];
    snprintf(line, sizeof line, "CPUBENCH %s secs=%.3f rc=%ld%s\n", name, end - t0, (long)rc,
             timedout ? " timeout" : "");
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
    BPTR lf = IDOS->Open(logname, MODE_READWRITE);
    if (lf) {
        IDOS->ChangeFilePosition(lf, 0, OFFSET_END);
        IDOS->FPuts(lf, line);
        IDOS->Close(lf);
    }
    IExec->FreeSignal(sig);
    IExec->FreeVec((APTR)hist);
    eclock_close();
    return 0;
}
