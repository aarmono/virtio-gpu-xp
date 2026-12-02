/*
 * drvinst.exe - install viogpu.inf on the virtio-vga device without the
 * Found New Hardware wizard. Run inside the guest:
 *
 *     drvinst.exe [path\to\viogpu.inf]
 *
 * With no argument it uses viogpu.inf next to the executable. XP still shows
 * its unsigned-driver prompt.
 */

#include <windows.h>
#include <stdio.h>
#include <newdev.h>

#define HARDWARE_ID "PCI\\VEN_1AF4&DEV_1050"

int __cdecl
main(
    int argc,
    char **argv
    )
{
    char inf[MAX_PATH];
    char *slash;
    BOOL reboot = FALSE;

    if (argc > 1) {
        if (GetFullPathNameA(argv[1], sizeof(inf), inf, NULL) == 0) {
            printf("bad path: %s\n", argv[1]);
            return 2;
        }
    } else {
        if (GetModuleFileNameA(NULL, inf, sizeof(inf) - 16) == 0) {
            return 2;
        }
        slash = strrchr(inf, '\\');
        if (slash == NULL) {
            return 2;
        }
        strcpy(slash + 1, "viogpu.inf");
    }

    printf("installing %s on %s\n", inf, HARDWARE_ID);
    if (!UpdateDriverForPlugAndPlayDevicesA(NULL, HARDWARE_ID, inf, INSTALLFLAG_FORCE, &reboot)) {
        printf("failed: error 0x%08lx\n", GetLastError());
        return 1;
    }

    printf("installed%s\n", reboot ? "; reboot required" : "");
    return 0;
}
