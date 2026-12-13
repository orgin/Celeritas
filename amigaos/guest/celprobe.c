/*
 * CelProbe: loads the Celeritas bsdsocket.library when QEMU has the
 * Celeritas socket device. Return code 0: loaded, the system uses it;
 * 5 (WARN): no device, start Roadshow as usual. Then, either way, the
 * optional parts:
 * celaccel.library (host memory copies and fills), celdt.library (host
 * datatypes: JPEG and PNG decoded by the host; z.library's Uncompress) and
 * celxad.library (archive entries of xadmaster.library decoded by the
 * host), each only with its device.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>

#define VSTRING "CelProbe 1.5 (13.12.2026)"
static const char __attribute__((used)) verstag[] = "$VER: " VSTRING;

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
    int rc = 0;
    struct Library *lib = IExec->OpenLibrary("SYS:Celeritas/bsdsocket.library", 4);
    if (lib == NULL) {
        printf("CelProbe: no Celeritas socket device\n");
        rc = 5;
    } else if (!lib->lib_IdString || !strstr((const char *)lib->lib_IdString, "Celeritas")) {
        /* a bsdsocket.library was already in memory (Roadshow's, opened by
           something that ran earlier): exec gives that one back */
        printf("CelProbe: %s was loaded before CelProbe ran: Roadshow is used.\n"
               "CelProbe: run C:CelProbe earlier in S:Startup-Sequence (CelInstall does it).\n",
               lib->lib_IdString ? (char *)lib->lib_IdString : "bsdsocket.library");
        IExec->CloseLibrary(lib);
        rc = 5;
    } else {
        printf("CelProbe: %s\n", (char *)lib->lib_IdString);
        IExec->CloseLibrary(lib); /* stays in memory: it is never unloaded */
    }
    /* the optional parts, also without the socket device (a system on the
       emulated network card): each starts only with its device. The
       accelerator also patches the C libraries that are in memory, so
       clib4 is loaded first (when there is one). */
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
        printf("CelProbe: %s, %lu libraries helped by the host (jpeg/png.datatype, z.library)\n", (char *)lib->lib_IdString, n);
        IExec->DropInterface((struct Interface *)IDt);
    } else {
        printf("CelProbe: no host datatypes\n");
    }
    if (lib) {
        IExec->CloseLibrary(lib);
    }
    /* host archive decoding: the same interface layout (Install after Clone);
       it stays in memory and keeps xadmaster.library open */
    lib = IExec->OpenLibrary("SYS:Celeritas/celxad.library", 1);
    IDt = lib ? (struct CelDTIFace *)IExec->GetInterface(lib, "main", 1, NULL) : NULL;
    if (IDt) {
        uint32 n = IDt->Install();
        printf("CelProbe: %s, %s\n", (char *)lib->lib_IdString,
               n ? "xadmaster.library helped by the host" : "xadmaster.library not helped (version)");
        IExec->DropInterface((struct Interface *)IDt);
    } else {
        printf("CelProbe: no host archive decoding\n");
    }
    if (lib) {
        IExec->CloseLibrary(lib);
    }
    return rc;
}
