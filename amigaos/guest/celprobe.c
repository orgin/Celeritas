/*
 * CelProbe: loads the Celeritas bsdsocket.library when QEMU has the
 * Celeritas socket device. Return code 0: loaded, the system uses it;
 * 5 (WARN): no device, start Roadshow as usual.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <proto/exec.h>

int main(void)
{
    struct Library *lib = IExec->OpenLibrary("SYS:Celeritas/bsdsocket.library", 4);
    if (lib == NULL) {
        printf("CelProbe: no Celeritas socket device\n");
        return 5;
    }
    printf("CelProbe: %s\n", (char *)lib->lib_IdString);
    IExec->CloseLibrary(lib); /* stays in memory: it is never unloaded */
    /* the accelerator is optional: without its device the library does not
       start. It also patches the C libraries that are in memory, so clib4
       is loaded first (when there is one). */
    struct Library *clib4 = IExec->OpenLibrary("clib4.library", 2);
    lib = IExec->OpenLibrary("SYS:Celeritas/celaccel.library", 1);
    if (clib4) {
        IExec->CloseLibrary(clib4);
    }
    printf("CelProbe: %s\n", lib ? (char *)lib->lib_IdString : "no accelerator");
    if (lib) {
        IExec->CloseLibrary(lib);
    }
    return 0;
}
