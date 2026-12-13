/*
 * dismounttest DEV: FILE - celfs dismount and restart (ACTION_SHUTDOWN).
 * Writes FILE, dismounts DEV keeping its device node (the handler ends,
 * the host frees the partition's slot), then reads FILE again: DOS starts
 * a new handler, which must mount the partition again and see the data.
 * Before celfs 0.16 the handler did not know ACTION_SHUTDOWN, and the
 * host slot stayed in use, so the restart could not mount it.
 * Then Inhibit on and off (the host drops the volume while inhibited and
 * reads it again after): FILE must read the same, and a lock on it taken
 * before must still work (the volume is the same one).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <dos/mount.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc != 3) {
        IDOS->Printf("usage: dismounttest DEV: FILE\n");
        return RETURN_FAIL;
    }
    static const char text[] = "dismounttest data\n";
    BPTR f = IDOS->Open(argv[2], MODE_NEWFILE);
    if (!f) {
        IDOS->Printf("DISMOUNT FAIL cannot write %s (%ld)\n", argv[2], IDOS->IoErr());
        return RETURN_FAIL;
    }
    IDOS->Write(f, text, sizeof text - 1);
    IDOS->Close(f);
    int rc = RETURN_OK;
    for (int round = 1; round <= 2; round++) {
        if (!IDOS->DismountDevice(argv[1], DMDF_KEEPDEVICE, NULL)) {
            IDOS->Printf("DISMOUNT FAIL round %ld: DismountDevice %s: error %ld\n", round, argv[1], IDOS->IoErr());
            return RETURN_FAIL;
        }
        char buf[64] = {0};
        f = IDOS->Open(argv[2], MODE_OLDFILE);
        int32 n = f ? IDOS->Read(f, buf, sizeof buf - 1) : -1;
        int32 err = f ? 0 : IDOS->IoErr();
        if (f) {
            IDOS->Close(f);
        }
        if (n == (int32)(sizeof text - 1) && !memcmp(buf, text, n)) {
            IDOS->Printf("DISMOUNT ok round %ld: dismounted %s, read %s back after the restart\n", round, argv[1],
                         argv[2]);
        } else {
            IDOS->Printf("DISMOUNT FAIL round %ld: after the restart read %ld bytes (error %ld)\n", round, n, err);
            rc = RETURN_FAIL;
        }
    }
    BPTR held = IDOS->Lock(argv[2], SHARED_LOCK);
    if (!IDOS->Inhibit(argv[1], DOSTRUE) || !IDOS->Inhibit(argv[1], DOSFALSE)) {
        IDOS->Printf("DISMOUNT FAIL Inhibit %s: error %ld\n", argv[1], IDOS->IoErr());
        rc = RETURN_FAIL;
    } else {
        char buf[64] = {0};
        f = IDOS->Open(argv[2], MODE_OLDFILE);
        int32 n = f ? IDOS->Read(f, buf, sizeof buf - 1) : -1;
        if (f) {
            IDOS->Close(f);
        }
        BOOL ok = n == (int32)(sizeof text - 1) && !memcmp(buf, text, n);
        IDOS->Printf("DISMOUNT %s after Inhibit on and off: read %ld bytes\n", ok ? "ok" : "FAIL", n);
        if (!ok) {
            rc = RETURN_FAIL;
        }
        struct ExamineData *ed = held ? IDOS->ExamineObjectTags(EX_FileLockInput, held, TAG_END) : NULL;
        BOOL lk = ed && ed->FileSize == (int64)(sizeof text - 1);
        IDOS->Printf("DISMOUNT %s a lock taken before the Inhibit still works (error %ld)\n", lk ? "ok" : "FAIL",
                     lk ? 0 : IDOS->IoErr());
        if (ed) {
            IDOS->FreeDosObject(DOS_EXAMINEDATA, ed);
        }
        if (!lk) {
            rc = RETURN_FAIL;
        }
    }
    if (held) {
        IDOS->UnLock(held);
    }
    IDOS->Delete(argv[2]);
    return rc;
}
