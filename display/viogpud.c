/*
 * viogpud.dll - virtio-gpu GDI display driver for Windows XP.
 *
 * Skeleton only: refuses to load. It exists to prove the toolchain; see the
 * design document for what goes here.
 */

#include <stddef.h>
#include <stdarg.h>
#include <limits.h>
#include <windef.h>
#include <wingdi.h>
#include <winddi.h>

BOOL
DrvEnableDriver(
    ULONG iEngineVersion,
    ULONG cj,
    PDRVENABLEDATA pded
    )
{
    UNREFERENCED_PARAMETER(iEngineVersion);
    UNREFERENCED_PARAMETER(cj);
    UNREFERENCED_PARAMETER(pded);

    return FALSE;
}
