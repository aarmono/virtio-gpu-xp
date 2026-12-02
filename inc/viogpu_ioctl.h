/*
 * Private interface between the display driver (viogpud.dll) and the
 * miniport (viogpu.sys). DESIGN.md section 6.3.
 */

#ifndef VIOGPU_IOCTL_H
#define VIOGPU_IOCTL_H

#define VIOGPU_CTL_CODE(n) \
    CTL_CODE(FILE_DEVICE_VIDEO, 0x800 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * Push a rectangle of the framebuffer to the host.
 * Input: VIOGPU_RECT in screen pixels, right and bottom exclusive (a RECTL).
 */
#define IOCTL_VIOGPU_FLUSH      VIOGPU_CTL_CODE(0)

typedef struct _VIOGPU_RECT {
    LONG Left;
    LONG Top;
    LONG Right;
    LONG Bottom;
} VIOGPU_RECT;

#endif /* VIOGPU_IOCTL_H */
