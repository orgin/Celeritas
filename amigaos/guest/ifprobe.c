/* ifprobe: shows whether newlib.library and clib4.library hand every opener
   the same "main" interface, and what their copy slots point to (to decide
   how celaccel.library replaces memcpy/memmove/bcopy).
   SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <proto/exec.h>

extern struct Interface *INewlib;

static void slots(const char *what, struct Interface *i, const int *offs, const char **names, int n)
{
    printf("%s %p flags %lx refcount %lu\n", what, (void *)i, (unsigned long)i->Data.Flags,
           (unsigned long)i->Data.RefCount);
    for (int k = 0; k < n; k++) {
        printf("  %s @%d = %p\n", names[k], offs[k], *(void **)((char *)i + offs[k]));
    }
}

int main(void)
{
    static const int noffs[] = { 1940, 1944, 2028 }, coffs[] = { 2676, 2664, 2696 };
    static const char *names[] = { "memcpy", "memmove", "bcopy" };
    slots("own INewlib", INewlib, noffs, names, 3);
    struct Library *nl = IExec->OpenLibrary("newlib.library", 0);
    if (nl) {
        printf("newlib.library %d.%d base %p\n", nl->lib_Version, nl->lib_Revision, (void *)nl);
        struct Interface *a = IExec->GetInterface(nl, "main", 1, NULL);
        struct Interface *b = IExec->GetInterface(nl, "main", 1, NULL);
        if (a) slots("newlib main #1", a, noffs, names, 3);
        if (b) slots("newlib main #2", b, noffs, names, 3);
        if (a) IExec->DropInterface(a);
        if (b) IExec->DropInterface(b);
        IExec->CloseLibrary(nl);
    }
    for (int round = 0; round < 2; round++) {
        struct Library *cl = IExec->OpenLibrary("clib4.library", 0);
        if (!cl) {
            printf("no clib4.library\n");
            break;
        }
        printf("clib4.library %d.%d base %p (open %d)\n", cl->lib_Version, cl->lib_Revision, (void *)cl, round);
        struct Interface *a = IExec->GetInterface(cl, "main", 1, NULL);
        if (a) {
            slots("clib4 main", a, coffs, names, 3);
            IExec->DropInterface(a);
        }
        IExec->CloseLibrary(cl);
    }
    return 0;
}
