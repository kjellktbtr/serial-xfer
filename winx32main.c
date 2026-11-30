/* winx32main.c — the CRT entry point for the Win32 build of the agent.
 *
 * winx.c defines WinMain(HINSTANCE, HINSTANCE, LPSTR, int) and nothing else.
 * Open Watcom's 32-bit start-up wants an entry symbol named `main`, so this
 * file supplies one that simply calls WinMain.  Keeping it separate means
 * winx.c needs no #ifdef for either build: it defines WinMain, and whichever
 * start-up code the linker picks calls it.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <windows.h>

int PASCAL WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmd, int nShow);

int main(void)
{
    return WinMain(GetModuleHandleA(0), 0, GetCommandLineA(), SW_SHOWNORMAL);
}
