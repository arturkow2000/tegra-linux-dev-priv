# L4T R16 libnvwsi window interface

Reconstructed from the disassembly of the L4T R16.5 `libnvwsi.so` and
`libEGL.so.1` (addresses below are in those files). ARM EABI, all
pointers and `u32` are 32 bits.

## Common types

```c
typedef u32 NvError;            /* 0 success, 2 not supported, 6 no memory */

typedef struct {                /* 8 bytes */
	u32 syncpt_id;
	u32 value;
} NvRmFence;

typedef struct {                /* 32 bytes */
	u32 width;
	u32 height;
	u32 color_format;       /* NvColorFormat */
	u32 layout;             /* 1 = pitch linear */
	u32 pitch;
	NvRmMemHandle mem;      /* 0: no buffer */
	u32 offset;
	void *base;             /* CPU mapping, may be NULL */
} NvRmSurface;
```

## Creating a window

libEGL (`eglCreateWindowSurface`, call at `0x1c218`):

```c
NvError NvWsiWindowCreate(ctx, NativeWindowType native,
			  u32 color_format,     /* config +0xc */
			  u8 flag,              /* config +0x40 != 0 */
			  u32 extra,            /* surface +0x21c, or 0xE8000 */
			  NvWsiWindow **out);   /* surface +0x8 */
```

0 is success, `0x10001` makes it `EGL_BAD_MATCH`, anything else
`EGL_BAD_NATIVE_WINDOW`. The original's Null backend refuses a non-zero
`extra`.

Inside the original, `NvWsiWindowCreate` asks each backend's window
probe (`vtbl+0x10`) and creates the backend window (`vtbl+0x20`), then
wraps it in a 0x114-byte object (`0x2c18`) which is what libEGL gets. We
can hand libEGL our own object directly.

## The window object as libEGL uses it

| Offset | Use |
|--------|-----|
| `+0x00` | `void destroy(W)`, when the surface is destroyed (`0x1b11c`, `0x1ced8`) |
| `+0x18` | `u32` flags: bit 0 to surface `+0x193`, bit 2 to `+0x194`. Null: 1 |
| `+0x1c` | `get_buffers`, see below |
| `+0x20` | `present`, see below |
| `+0x24` | optional (four extra args, probably post sub buffer); the original sets it to NULL unless flag bit 2 |
| `+0x28` | `NvError fn(W, void *out)`, only when the surface has NVIDIA's scaling config (surface `+0x19c` bit 0) |
| `+0x2c`, `+0x30` | forwarded to the backend by the original; not seen called |

### get_buffers (`+0x1c`)

Called when the surface needs a (new) back buffer: at creation and
after each present (libEGL sets surface flag `0x200`, checked at
`0x1a650`). Call at `0x1a7f4`:

```c
NvError get_buffers(W, NvRmSurface *color, NvRmSurface *aux1,
		    NvRmSurface *aux2, u8 a,  /* (surface flags >> 8) & 1 */
		    NvRmFence *fences,        /* surface +0x1d4, room for 4 */
		    u32 *num_fences,          /* surface +0x1f4 */
		    u8 *b);                   /* surface +0x1a4 */
```

- `color` is the buffer to render into. `mem == 0` means none. A
  different width than before resizes the surface (`0x1a1b0`).
- `aux1`/`aux2` go to surface `+0xf0`/`+0xb0`; Null zeroes them.
- `fences` are waited on before rendering into the buffer (its release
  fences). Null reports one, copied from its last present.

### present (`+0x20`)

`eglSwapBuffers` (`0x1d608`, `0x1d7b4`):

```c
NvError present(W, const NvRmFence *done,   /* rendering finished */
		u32 c,                      /* surface +0x1f8 */
		u8 d,                       /* (surface flags >> 8) & 1 */
		u8 e);                      /* (surface flags >> 17) & 1 */
```

Before calling it, libEGL waits for the previous frame's fence
(`NvRmFenceWait(rm, surface+0x1fc, -1)`) and stores `done` there. Only a
return of 1 is an error (`EGL_BAD_CURRENT_SURFACE`); Null returns 2.

## The original Null backend window (reference implementation)

Native window `0xC0000000 | width << 14 | height` (probe `0x1820`),
created by `0x1904`, 0x60 bytes:

- `+0x00` destroy (`0x18e0`): `NvRmMemHandleFree`, free.
- `+0x18` flags = 1.
- `+0x1c` get_buffers (`0x1860`): copy the `NvRmSurface` at `+0x38`
  out, zero `aux1`/`aux2`, report the fence at `+0x58` (if not -1) as
  the one fence, `*b = 0`.
- `+0x20` present (`0x1834`): store `*done` at `+0x58`, return 2.
- `+0x34` the backend state, `+0x38` the `NvRmSurface` (`layout` 1,
  `color_format` from `NvWsiWindowCreate`).

Its buffer is allocated with `NvRmSurfaceComputePitch(rm, 0, &surf)`,
`NvRmSurfaceComputeSize(&surf)`, `NvRmSurfaceComputeAlignment(rm, &surf)`,
`NvRmMemHandleCreate(rm, &surf.mem, size)` and
`NvRmMemAlloc(surf.mem, NULL, 0, align, 0)`, all from libnvrm. `rm` is
the device handle given to `NvWsiContextCreate`.
