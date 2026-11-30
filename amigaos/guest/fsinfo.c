/* fsinfo: prints FileSystem.resource entries and the DOS device nodes
   (seglist, globvec, startup, port and whether it is a
   file system vector port), to see which file system code DOS uses.
   SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <resources/filesysres.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>

int main(void)
{
    struct FileSysResource *fsr = IExec->OpenResource(FSRNAME);
    if (fsr) {
        IExec->Forbid();
        for (struct Node *n = fsr->fsr_FileSysEntries.lh_Head; n->ln_Succ; n = n->ln_Succ) {
            struct FileSysEntry *e = (struct FileSysEntry *)n;
            printf("FSR %-24s dostype %08lx ver %08lx flags %04lx seglist %08lx globvec %ld\n",
                   n->ln_Name ? n->ln_Name : "-", e->fse_DosType, e->fse_Version, e->fse_PatchFlags,
                   (uint32)e->fse_SegList, e->fse_GlobalVec);
        }
        IExec->Permit();
    }
    struct DosList *dl = IDOS->LockDosList(LDF_DEVICES | LDF_READ);
    while ((dl = IDOS->NextDosEntry(dl, LDF_DEVICES))) {
        struct DeviceNode *dn = (struct DeviceNode *)dl;
        const UBYTE *nm = BADDR(dn->dn_Name);
        printf("DEV %-8.*s port %p seglist %08lx globvec %ld startup %08lx handler %08lx\n",
               nm ? nm[0] : 0, nm ? (const char *)nm + 1 : "", dn->dn_Port, (uint32)dn->dn_SegList,
               dn->dn_GlobVec, (uint32)dn->dn_Startup, (uint32)dn->dn_Handler);
        if (dn->dn_Port) {
            /* the handler's port: a vector port (FSVP) or a plain one */
            struct MsgPort *mp = dn->dn_Port;
            struct Task *t = mp->mp_SigTask;
            printf("    port type %d name %s task %s fsvp %p\n", mp->mp_Node.ln_Type,
                   mp->mp_Node.ln_Name ? mp->mp_Node.ln_Name : "-", t && t->tc_Node.ln_Name ? t->tc_Node.ln_Name : "-",
                   IDOS->GetFileSystemVectorPort(mp, FS_VECTORPORT_VERSION));
        }
    }
    IDOS->UnLockDosList(LDF_DEVICES | LDF_READ);
    return 0;
}
