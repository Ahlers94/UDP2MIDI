/*
 * startup_nocrt.c -- ONLY for the MinGW "no C runtime" build (see README).
 *
 * The program calls no C library function, so instead of the toolchain's
 * start-up code (which on current MinGW-w64 contains CMOV instructions that
 * crash a Pentium 133 or K6-2 before the window even appears) we link this
 * tiny entry point. It also provides memset/memcpy/memmove because GCC may
 * emit calls to them for struct copies and zero-initialisation.
 *
 * Do not add this file to a Watcom or MSVC build; those link their own CRT.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifdef __GNUC__
/* Stop GCC turning these loops back into calls to themselves. */
#define NOPATTERN __attribute__((optimize("no-tree-loop-distribute-patterns")))
#else
#define NOPATTERN
#endif

NOPATTERN void *memset(void *d, int c, size_t n)
{
    unsigned char *p = (unsigned char *)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

NOPATTERN void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    while (n--) *dp++ = *sp++;
    return d;
}

NOPATTERN void *memmove(void *d, const void *s, size_t n)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    if (dp < sp) {
        while (n--) *dp++ = *sp++;
    } else {
        dp += n; sp += n;
        while (n--) *--dp = *--sp;
    }
    return d;
}

extern int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int);

void WinMainCRTStartup(void)
{
    STARTUPINFO si;
    int show = SW_SHOWDEFAULT;

    si.cb = sizeof(si);
    GetStartupInfo(&si);
    if (si.dwFlags & STARTF_USESHOWWINDOW) show = si.wShowWindow;
    ExitProcess((UINT)WinMain(GetModuleHandle(NULL), NULL, "", show));
}
