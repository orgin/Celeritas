/*
 * crc32 LABEL FILE: prints "APPCRC LABEL size crc" (CRC-32 as zlib) to the
 * console and the debug output; "APPCRC LABEL missing" when it cannot read.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <proto/exec.h>

int main(int argc, char **argv)
{
    static unsigned long table[256];
    for (unsigned long i = 0; i < 256; i++) {
        unsigned long c = i;
        for (int k = 0; k < 8; k++) {
            c = c & 1 ? 0xedb88320UL ^ (c >> 1) : c >> 1;
        }
        table[i] = c;
    }
    char line[300];
    FILE *f = argc > 2 ? fopen(argv[2], "rb") : NULL;
    if (!f) {
        snprintf(line, sizeof line, "APPCRC %s missing\n", argc > 1 ? argv[1] : "?");
    } else {
        static unsigned char buf[65536];
        unsigned long crc = 0xffffffffUL, size = 0;
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
            for (size_t i = 0; i < n; i++) {
                crc = table[(crc ^ buf[i]) & 0xff] ^ (crc >> 8);
            }
            size += n;
        }
        fclose(f);
        snprintf(line, sizeof line, "APPCRC %s %lu %08lx\n", argv[1], size, crc ^ 0xffffffffUL);
    }
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
    return 0;
}
