/* celaddr: prints where exec's copy functions are (for profiling).
   SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/utility.h>
int main(void)
{
    printf("IExec %p\n", (void *)IExec);
    printf("CopyMem %p\n", (void *)IExec->CopyMem);
    printf("CopyMemQuick %p\n", (void *)IExec->CopyMemQuick);
    printf("SetMem %p\n", (void *)IUtility->SetMem);
    printf("ClearMem %p\n", (void *)IUtility->ClearMem);
    printf("memcpy(newlib) %p\n", (void *)memcpy);
    printf("memmove(newlib) %p\n", (void *)memmove);
    printf("memset(newlib) %p\n", (void *)memset);
    return 0;
}
