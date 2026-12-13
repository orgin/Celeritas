/*
 * cliptest: test tool for celclip (the shared clipboard).
 *   cliptest WRITE FILE   the file's bytes (system charset) as an FTXT clip to unit 0
 *   cliptest READ FILE    the text clip of unit 0, as UTF-8, to the file
 *   cliptest RAW FILE     the clip of unit 0 as it is (IFF), to the file
 *   cliptest HOSTILE X    writes FORM 20 FTXT CHRS 0xFFFFFFFF + 1 KB to unit 0
 *                         and reads it back with celclip's reader: at most
 *                         the FORM's 8 bytes may come back (12-13 review: a
 *                         wrapped length check let 1 KB overrun a 17-byte
 *                         buffer); RETURN_OK when they do
 * Uses celclip's own FTXT and charset code.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define main celclip_main
#define CELCLIP_NO_VERSTAG
#include "celclip.c"
#undef main

static const char __attribute__((used)) verstag2[] = "\0$VER: cliptest 1.1 (13.12.2026) Celeritas test";

int main(void)
{
    int32 args[4] = { 0, 0, 0, 0 };
    int32 args5[5] = { 0, 0, 0, 0, 0 };
    struct RDArgs *rda = IDOS->ReadArgs("WRITE/S,READ/S,RAW/S,HOSTILE/S,FILE/A", args5, NULL);
    args[0] = args5[0], args[1] = args5[1], args[2] = args5[2], args[3] = args5[4];
    if (!rda) {
        IDOS->PrintFault(IDOS->IoErr(), "cliptest");
        return RETURN_FAIL;
    }
    int rc = RETURN_FAIL;
    load_charset();
    struct MsgPort *port = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct IOClipReq *io = IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOClipReq),
                                                     ASOIOR_ReplyPort, port, TAG_DONE);
    if (io && IExec->OpenDevice("clipboard.device", PRIMARY_CLIP, (struct IORequest *)io, 0) == 0) {
        if (args5[3]) {
            static uint8 evil[12 + 8 + 1024];
            memset(evil, 'A', sizeof evil);
            put32(evil, ID_FORM);
            put32(evil + 4, 20);
            put32(evil + 8, ID_FTXT);
            put32(evil + 12, ID_CHRS);
            put32(evil + 16, 0xffffffff);
            io->io_ClipID = 0;
            io->io_Offset = 0;
            io->io_Command = CMD_WRITE;
            io->io_Data = (STRPTR)evil;
            io->io_Length = sizeof evil;
            IExec->DoIO((struct IORequest *)io);
            io->io_Command = CMD_UPDATE;
            IExec->DoIO((struct IORequest *)io);
            uint32 n = 0;
            int32 id;
            uint8 *t = read_clip(io, &n, &id);
            IExec->FreeVec(t);
            rc = n <= 8 ? RETURN_OK : RETURN_FAIL;
            IDOS->Printf("CLIPTEST HOSTILE %s: %lu bytes read back (8 at most)\n", rc ? "FAIL" : "ok", n);
        } else if (args[0]) {
            BPTR f = IDOS->Open((STRPTR)args[3], MODE_OLDFILE);
            int64 n = f ? IDOS->GetFileSize(f) : -1;
            uint8 *b = n >= 0 ? IExec->AllocVecTags(n + 1, TAG_DONE) : NULL;
            if (b && IDOS->Read(f, b, n) == n && write_clip(io, b, n)) {
                rc = RETURN_OK;
            }
            IExec->FreeVec(b);
            if (f) {
                IDOS->Close(f);
            }
        } else if (args[2]) {
            static uint8 b[1 << 16];
            BPTR f = IDOS->Open((STRPTR)args[3], MODE_NEWFILE);
            io->io_ClipID = 0;
            io->io_Offset = 0;
            do {
                io->io_Command = CMD_READ;
                io->io_Data = (STRPTR)b;
                io->io_Length = sizeof b;
                if (IExec->DoIO((struct IORequest *)io)) {
                    break;
                }
                if (f && io->io_Actual) {
                    IDOS->Write(f, b, io->io_Actual);
                }
            } while (io->io_Actual);
            if (f) {
                IDOS->Close(f);
                rc = RETURN_OK;
            }
        } else {
            uint32 n = 0;
            int32 id;
            uint8 *t = read_clip(io, &n, &id);
            BPTR f = IDOS->Open((STRPTR)args[3], MODE_NEWFILE);
            if (f && (!t || IDOS->Write(f, t, n) == (int32)n)) {
                rc = t ? RETURN_OK : RETURN_WARN;
            }
            if (f) {
                IDOS->Close(f);
            }
            IExec->FreeVec(t);
        }
        IExec->CloseDevice((struct IORequest *)io);
    }
    IExec->FreeSysObject(ASOT_IOREQUEST, io);
    IExec->FreeSysObject(ASOT_PORT, port);
    IDOS->FreeArgs(rda);
    return rc;
}
