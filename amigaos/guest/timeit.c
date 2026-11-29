/*
 * timeit LABEL COMMAND...: runs COMMAND (output to T:timeit.out, whose
 * first 40 lines also go to the debug output) and prints
 * "APPTEST LABEL rc=N secs=S" to the console and the debug output.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "eclock.h"

int main(int argc, char **argv)
{
    char cmd[1024] = "";
    const char *infile = NULL;
    double a, b;
    if (argc < 3) {
        printf("usage: timeit LABEL COMMAND...\n");
        return 20;
    }
    for (int i = 2; i < argc; i++) {
        if (argv[i][0] == '<') {
            infile = argv[i] + 1; /* "<FILE": the command's input */
            continue;
        }
        if (strlen(cmd) + strlen(argv[i]) + 4 >= sizeof cmd) {
            break;
        }
        if (i > 2) {
            strcat(cmd, " ");
        }
        if (strchr(argv[i], ' ')) {
            strcat(cmd, "\"");
            strcat(cmd, argv[i]);
            strcat(cmd, "\"");
        } else {
            strcat(cmd, argv[i]);
        }
    }
    BPTR nil = IDOS->Open("T:timeit.out", MODE_NEWFILE);
    if (!nil) {
        nil = IDOS->Open("NIL:", MODE_NEWFILE);
    }
    BPTR in = infile ? IDOS->Open(infile, MODE_OLDFILE) : 0;
    a = eclock_now();
    int32 rc = IDOS->SystemTags(cmd, SYS_Input, in, SYS_Output, nil, SYS_Error, nil, NP_StackSize, 1000000,
                                TAG_DONE);
    b = eclock_now();
    IDOS->Close(nil);
    if (in) {
        IDOS->Close(in);
    }
    double t = b - a;
    char line[300];
    snprintf(line, sizeof line, "APPTEST %s rc=%ld secs=%.3f\n", argv[1], (long)rc, t);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
    /* the command's output (first 40 lines) to the debug output too */
    FILE *f = fopen("T:timeit.out", "r");
    if (f) {
        char l[200];
        for (int n = 0; n < 40 && fgets(l, sizeof l, f); n++) {
            IExec->DebugPrintF("  | %s%s", l, strchr(l, '\n') ? "" : "\n");
        }
        fclose(f);
    }
    return 0;
}
