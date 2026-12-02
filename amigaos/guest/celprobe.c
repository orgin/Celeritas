/*
 * CelProbe: loads the Celeritas bsdsocket.library when QEMU has the
 * Celeritas socket device. Return code 0: loaded, the system uses it;
 * 5 (WARN): no device, start Roadshow as usual. Then the optional parts:
 * celaccel.library (host memory copies and fills) and celdt.library (host
 * datatypes: JPEG and PNG decoded by the host), each only with its device.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <proto/exec.h>

/* celdt.library's "main" interface */
struct CelDTIFace {
    struct InterfaceData Data;
    uint32 APICALL (*Obtain)(struct CelDTIFace *Self);
    uint32 APICALL (*Release)(struct CelDTIFace *Self);
    void APICALL (*Expunge)(struct CelDTIFace *Self);
    struct Interface *APICALL (*Clone)(struct CelDTIFace *Self);
    uint32 APICALL (*Install)(struct CelDTIFace *Self);
};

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
    /* host datatypes: the library stays in memory, the datatypes it takes
       over stay open */
    lib = IExec->OpenLibrary("SYS:Celeritas/celdt.library", 1);
    struct CelDTIFace *IDt = lib ? (struct CelDTIFace *)IExec->GetInterface(lib, "main", 1, NULL) : NULL;
    if (IDt) {
        uint32 n = IDt->Install();
        printf("CelProbe: %s, %lu datatypes decoded by the host\n", (char *)lib->lib_IdString, n);
        IExec->DropInterface((struct Interface *)IDt);
    } else {
        printf("CelProbe: no host datatypes\n");
    }
    if (lib) {
        IExec->CloseLibrary(lib);
    }
    return 0;
}
