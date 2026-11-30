/*
 * ifdump: the function addresses of the main interfaces of dos.library,
 * exec, utility.library and locale.library, one line each:
 *   LIBRARY INDEX ADDRESS NAME
 * For the profiling plugin's call counting (which function was called, by
 * whom). Names: ifnames.h, generated from the SDK's interface headers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/locale.h>
#include "ifnames.h"

static void dump(const char *lib, struct Interface *i, uint32 size, const char *const *names, uint32 nnames)
{
    APTR *vec = (APTR *)((uint8 *)i + sizeof(struct InterfaceData));
    uint32 n = (size - sizeof(struct InterfaceData)) / sizeof(APTR);
    if (n != nnames) {
        printf("# %s: %lu slots, %lu names: names do not match\n", lib, (unsigned long)n, (unsigned long)nnames);
    }
    for (uint32 k = 0; k < n; k++) {
        printf("%s %lu %08lx %s\n", lib, (unsigned long)k, (unsigned long)vec[k], k < nnames ? names[k] : "?");
    }
}

#define N(a) (sizeof(a) / sizeof((a)[0]))

int main(void)
{
    struct Library *ub = IExec->OpenLibrary("utility.library", 50);
    struct Library *lb = IExec->OpenLibrary("locale.library", 50);
    struct UtilityIFace *iu = ub ? (struct UtilityIFace *)IExec->GetInterface(ub, "main", 1, NULL) : NULL;
    struct LocaleIFace *il = lb ? (struct LocaleIFace *)IExec->GetInterface(lb, "main", 1, NULL) : NULL;
    dump("dos", (struct Interface *)IDOS, sizeof(struct DOSIFace), dos_names, N(dos_names));
    dump("exec", (struct Interface *)IExec, sizeof(struct ExecIFace), exec_names, N(exec_names));
    if (iu) {
        dump("utility", (struct Interface *)iu, sizeof(struct UtilityIFace), utility_names, N(utility_names));
    }
    if (il) {
        dump("locale", (struct Interface *)il, sizeof(struct LocaleIFace), locale_names, N(locale_names));
    }
    return 0;
}
