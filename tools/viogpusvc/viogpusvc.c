/*
 * viogpusvc.exe - host-resize helper for the virtio-gpu XP driver.
 * DESIGN.md 5.6.
 *
 * Runs in the user's session (the INF adds it to the Run key). It polls the
 * display driver for the size the host would like, and when that size
 * changes it switches the desktop to it. It never acts on the size that was
 * current when it started, so a resolution chosen in Display Properties
 * stays until the host window is actually resized.
 */

#include <windows.h>
#include "viogpu_ioctl.h"

#define POLL_INTERVAL_MS    500

static BOOL
QueryPreferredMode(
    VIOGPU_PREFERRED_MODE *Mode
    )
{
    HDC hdc;
    int result;

    hdc = CreateDCA("DISPLAY", NULL, NULL, NULL);
    if (hdc == NULL) {
        return FALSE;
    }
    result = ExtEscape(hdc, VIOGPU_ESCAPE_GET_PREFERRED_MODE, 0, NULL,
                       sizeof(*Mode), (LPSTR)Mode);
    DeleteDC(hdc);
    return result > 0;
}

static VOID
ApplyMode(
    ULONG Width,
    ULONG Height
    )
{
    DEVMODEA dm;

    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);

    /* Already there? */
    if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmPelsWidth == Width && dm.dmPelsHeight == Height) {
        return;
    }

    /*
     * The system caches the driver's mode list. Asking for an out-of-range
     * mode number and then for mode 0 makes it ask the driver again, so a
     * size the host has only just chosen is known.
     */
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    EnumDisplaySettingsA(NULL, 0xFFFFFF, &dm);
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    EnumDisplaySettingsA(NULL, 0, &dm);

    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    dm.dmPelsWidth = Width;
    dm.dmPelsHeight = Height;
    dm.dmBitsPerPel = 32;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;

    /* Not saved to the registry: the next boot starts from the user's choice. */
    ChangeDisplaySettingsExA(NULL, &dm, NULL, 0, NULL);
}

int WINAPI
WinMain(
    HINSTANCE hInstance,
    HINSTANCE hPrevInstance,
    LPSTR lpCmdLine,
    int nCmdShow
    )
{
    VIOGPU_PREFERRED_MODE mode;
    ULONG lastCount = 0;
    BOOL haveCount = FALSE;
    HANDLE mutex;

    UNREFERENCED_PARAMETER(hInstance);
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    /* One instance per session. */
    mutex = CreateMutexA(NULL, TRUE, "viogpusvc-single-instance");
    if (mutex == NULL || GetLastError() == ERROR_ALREADY_EXISTS) {
        return 0;
    }

    for (;;) {
        /* The query fails while another display driver is active; keep trying. */
        if (QueryPreferredMode(&mode)) {
            if (!haveCount) {
                lastCount = mode.ChangeCount;
                haveCount = TRUE;
            } else if (mode.ChangeCount != lastCount) {
                lastCount = mode.ChangeCount;
                ApplyMode(mode.Width, mode.Height);
            }
        }
        Sleep(POLL_INTERVAL_MS);
    }
}
