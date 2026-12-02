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

/*
 * Hardware cursor. The shape lives in a VIOGPU_CURSOR_SIZE square of 32-bit
 * B,G,R,A pixels owned by the miniport; the display driver writes it directly.
 * X and Y are the hot spot's screen position.
 */
#define VIOGPU_CURSOR_SIZE      64

/* Output: PVOID, the kernel address of the cursor pixel buffer. */
#define IOCTL_VIOGPU_GET_CURSOR_BUFFER  VIOGPU_CTL_CODE(1)

/* Input: VIOGPU_CURSOR_SHAPE. The pixels are already in the buffer. */
#define IOCTL_VIOGPU_SET_CURSOR         VIOGPU_CTL_CODE(2)

/* Input: VIOGPU_CURSOR_POS. */
#define IOCTL_VIOGPU_MOVE_CURSOR        VIOGPU_CTL_CODE(3)

typedef struct _VIOGPU_CURSOR_POS {
    LONG X;
    LONG Y;
    ULONG Visible;
} VIOGPU_CURSOR_POS;

typedef struct _VIOGPU_CURSOR_SHAPE {
    VIOGPU_CURSOR_POS Pos;
    ULONG HotX;
    ULONG HotY;
} VIOGPU_CURSOR_SHAPE;

/*
 * Host resize (DESIGN.md 5.6). The miniport tracks the size the host would
 * like the guest to use; ChangeCount goes up each time that size changes.
 * Output: VIOGPU_PREFERRED_MODE.
 */
#define IOCTL_VIOGPU_GET_PREFERRED_MODE VIOGPU_CTL_CODE(4)

typedef struct _VIOGPU_PREFERRED_MODE {
    ULONG Width;
    ULONG Height;
    ULONG ChangeCount;
} VIOGPU_PREFERRED_MODE;

/*
 * The same query for user mode: ExtEscape on a display DC with this code and
 * a VIOGPU_PREFERRED_MODE output buffer. Returns a positive value on success.
 */
#define VIOGPU_ESCAPE_GET_PREFERRED_MODE    0x00011001

#endif /* VIOGPU_IOCTL_H */
