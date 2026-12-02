/*
 * Checked-build logging to I/O port 0xE9, which QEMU's isa-debugcon device
 * (-debugcon file:...) writes to a host file. Same channel as the miniport.
 */

#include "driver.h"

#if DBG

int __cdecl _vsnprintf(char *buffer, size_t count, const char *format, va_list args);
void __outbyte(unsigned short port, unsigned char data);
#pragma intrinsic(__outbyte)

VOID __cdecl
DbgLog(
    const char *pszFormat,
    ...
    )
{
    char text[200];
    const char *p;
    va_list args;

    va_start(args, pszFormat);
    _vsnprintf(text, sizeof(text) - 1, pszFormat, args);
    va_end(args);
    text[sizeof(text) - 1] = '\0';

    for (p = "viogpud: "; *p != '\0'; p++) {
        __outbyte(0xE9, (unsigned char)*p);
    }
    for (p = text; *p != '\0'; p++) {
        __outbyte(0xE9, (unsigned char)*p);
    }
}

#endif
