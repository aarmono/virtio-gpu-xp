/*
 * viogpu.sys - virtio-gpu video miniport for Windows XP.
 *
 * Skeleton only: registers with videoprt and claims no device. It exists to
 * prove the toolchain; see the design document for what goes here.
 */

#include "dderror.h"
#include "devioctl.h"
#include "miniport.h"
#include "ntddvdeo.h"
#include "video.h"

typedef struct _VIOGPU_DEVICE_EXTENSION {
    ULONG Reserved;
} VIOGPU_DEVICE_EXTENSION, *PVIOGPU_DEVICE_EXTENSION;

static VP_STATUS
ViogpuFindAdapter(
    PVOID HwDeviceExtension,
    PVOID HwContext,
    PWSTR ArgumentString,
    PVIDEO_PORT_CONFIG_INFO ConfigInfo,
    PUCHAR Again
    )
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);
    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(ArgumentString);
    UNREFERENCED_PARAMETER(ConfigInfo);

    *Again = FALSE;
    return ERROR_DEV_NOT_EXIST;
}

static BOOLEAN
ViogpuInitialize(
    PVOID HwDeviceExtension
    )
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);
    return FALSE;
}

static BOOLEAN
ViogpuStartIO(
    PVOID HwDeviceExtension,
    PVIDEO_REQUEST_PACKET RequestPacket
    )
{
    UNREFERENCED_PARAMETER(HwDeviceExtension);

    RequestPacket->StatusBlock->Status = ERROR_INVALID_FUNCTION;
    return TRUE;
}

ULONG
DriverEntry(
    PVOID Context1,
    PVOID Context2
    )
{
    VIDEO_HW_INITIALIZATION_DATA initData;

    VideoPortZeroMemory(&initData, sizeof(initData));
    initData.HwInitDataSize = sizeof(initData);
    initData.AdapterInterfaceType = PCIBus;
    initData.HwFindAdapter = ViogpuFindAdapter;
    initData.HwInitialize = ViogpuInitialize;
    initData.HwStartIO = ViogpuStartIO;
    initData.HwDeviceExtensionSize = sizeof(VIOGPU_DEVICE_EXTENSION);

    return VideoPortInitialize(Context1, Context2, &initData, NULL);
}
