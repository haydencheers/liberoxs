# Drawing on the Mac's GPU

Windows programs get Vulkan 1.3, OpenGL 2.1 and Direct3D 9, drawn by the Mac's GPU. Direct3D 11 and 12 are drawn by the processor. [V] is checked on this Mac (M4 Pro); [I] is from reading or judgement.

![A match of 0 A.D.](0ad.png)

(0 A.D. and its art: Wildfire Games, CC BY-SA 3.0.)

## The way of a picture

```
program (Arm, or Intel by FEX)
  opengl32.dll -> mesa_gallium.dll (Mesa's Zink: OpenGL as Vulkan)
  vulkan-1.dll -> vulkan_liberoxs.dll (Mesa's Venus: Vulkan as messages)
    \\.\LxGpu   ntos/io/liberoxs/lxgpu.c, in Windows' kernel
      kstart    host/kgpu.c
        lxrender   one process per program: virglrenderer's Venus part, in a sandbox
          KosmicKrisp (Vulkan on Metal; brew install mesa) -> the GPU
```

Messages and pictures are in memory that the program and the renderer both have; Windows' kernel is asked only to make it, to wake the renderer and to wait.
A crash in the renderer ends the drawing of one program, not Windows. The finished picture is copied into the program's window.

Without the renderer, KosmicKrisp or the drivers on Windows' disk, OpenGL is drawn by the processor, as before.

## Direct3D

**8, 9 and DirectDraw** are Wine's (`wined3d`, which LiberNT has), drawing through OpenGL, so they go the way above. Two things had to be fixed [V]:

- Wine draws through a hidden window of no height. Its picture without a size ended the renderer. The driver now says such a window is one row high, and the renderer refuses no picture for it.
- OpenGL offered a window format that keeps a copy of the last picture. Wine chose it, and the copy back ended the program or left it waiting for ever. With Zink it is not offered.

A test program (`tests/gpu/d3d9.c`, shaders 2.0, a texture, 300 triangles, 640x480), pixels read back: 0 wrong; 1,344 frames/s Arm, 1,376 64-bit Intel, 1,211 32-bit Intel [V, 24 Dec 2026].
Not tried: a game, Direct3D 8 or DirectDraw on their own. Programs are told the adapter is "Microsoft Basic Render Driver"; one that refuses software drawing could refuse it.

**11 and 12** [V, 28 Dec 2026]: LiberNT's own runtime and its software drivers, for Arm and both Intel kinds. Their frames go to a compositor, which does not run here, so
windows stayed black. Patch 0064 (`LIBEROXS_WRITE_WINDOW`) has them drawn into the window instead, by a way LiberNT has already. A Direct3D 11 test program: every pixel
right on Arm, 64-bit and 32-bit Intel, 333 to 421 frames/s. Not done: pictures given to DirectComposition are not shown; and if the software graphics device is switched off,
a Direct3D 12 program learns of it one frame late. Direct3D 10 on its own, games and Firefox were not tried on this version.

LiberNT also installs software Vulkan and OpenGL drivers now. Patch 0063 keeps ours in front of them, or programs would leave the GPU. The graphics comparison before and
after the update showed no slowdown [V]. Looked at on the way to the GPU:

- *DXVK* (Direct3D as Vulkan, what Linux games use): **works in a trial** (25 December 2026, below).
- *Mesa's own driver for them on Zink* (`d3d10zink`) builds from LiberNT's sources, at most to Direct3D 10.

## Waiting for ever for a picture

Three of LiberNT's tests stopped at a window's second or third picture, fixed in `gpu/venus/venus.cmake` [V, 24 Dec 2026]:

- A window that is not shown was not given its pictures. Zink had taken one of the window's few to draw in, and has it back only by showing it.
- A window had one picture only. Drawing on the front of a window (DirectDraw's blit to the screen) holds one while it asks for the next. Now two.
- Handing a picture to Venus' own thread to show could wait without end (`wgl_render`). The thread that asks shows it now. Why the other one stuck was not found.

After the three, the OpenGL, Direct3D 9 and Vulkan test programs draw every pixel right, Arm and both Intel, no slower than below [V].

## Building it

`tools/gpu.sh arm64 arm64ec x86` builds the drivers from LiberNT's Mesa, which stays unchanged: `gpu/venus` has our parts and the few changed lines.
`ninja liberntimg` puts them on the image, `tools/liberoxs --update` on an existing disk. `tools/run-kstart.sh` builds the renderer (`tools/renderer.sh`) when needed.
The renderer and its use of KosmicKrisp come from linoxs (`gpu/renderer`), with Hayden's permission under this project's licence; `gpu/renderer/virglrenderer` is MIT.

## What was measured [V, 24 Dec 2026]

A test program (`tests/gpu/gl.c`): 300 triangles in a 640x480 window, the picture reaching the window, its pixels read back and compared (0 wrong).

| Program | Processor (before) | GPU |
|---|---|---|
| Arm | 86 frames/s | 1,631 |
| Intel, 64-bit | 70 | 1,632 |
| Intel, 32-bit | 16 | 1,503 |

Vulkan (`tests/gpu/vk.c`), a round of 16 MB copied and checked, 200 times: 0.36 ms Arm, 0.33 ms Intel, 0 wrong.

**0 A.D.** release 28 (64-bit Intel, unchanged, its own installer): installs in 94 s, starts, and plays a match against the computer. 129 to 198 frames/s at the start of
a match at 1280x800 without a frame limit, 4 processors, 4 GB; 58 with the game's own limits, two and a half minutes into a faster match with other tests running beside it.
Not tried: a long match with hundreds of units, more than one player, and whether its sound is right (the sound code ran, into nothing).

## What the game needed besides graphics

- `vcruntime140_1.dll`: LiberNT has it for Intel but did not put it on the Arm image.
- The processor's speed in the registry (`~MHz`): measured at start by a chain of additions.
- The firmware's table about the computer (SMBIOS): made by `host/ksmbios.c`; model, processor, memory, and no serial number.
- A list of ACPI tables that is not empty: one valid table that describes nothing.

## Known limits

- OpenGL is 2.1; `MESA_GL_VERSION_OVERRIDE=3.3` lets programs try 3.3 [I, as in linoxs].
- No `VK_EXT_custom_border_color`: some edges of textures may be the wrong colour. Zink says so once per program.
- A picture is copied twice on its way to the screen.
- No geometry shaders and no transform feedback: Apple's GPUs have none.
- Clipping planes set without a shader (`glClipPlane`, old programs) cut nothing off. With a shader they do (`wgl_render`).

## Browsers

Firefox 162 for Arm, unchanged, draws with Direct3D 11 by LiberNT's software driver: no GPU, and its windows show (24 Dec 2026).
1280x800, processor time of `kstart` over 20 s, frames by the page's own count, one run each [V, 24 Dec 2026]:

| Page | Frames/s | Processor, % of one core |
|---|---|---|
| A long page scrolling | 60 | 38 |
| A video (made and played by the page) | 30, 7 of 1,238 dropped | 26 |
| Light 3D (WebGL, 4,000 triangles) | 60 | 117 |
| Heavy 3D (WebGL, a loop for every pixel) | 10 | 200 |

So only heavy 3D has much to gain. Tried [V]: `webgl.disable-angle` (WebGL by OpenGL). Firefox's sandbox keeps its graphics process from the GPU
device, and the processor's OpenGL gives 0.3 frames/s; with that sandbox off (a throwaway disk) the GPU was reached and the page stopped at its start.
It would be WebGL 1 only. Not tried: DXVK under Firefox.

## Trial: Direct3D 11 through DXVK (25 December 2026)

DXVK 2.7.1's `d3d11.dll` and `dxgi.dll` beside the test programs (64-bit and 32-bit Intel; DXVK ships none for Arm), and
a copy of the renderer that claims what the Mac's driver does not have (`geometryShader`, `fillModeNonSolid`,
`VK_KHR_pipeline_library`) and leaves them out again when it makes the real device.

| | Feature level | Wrong pixels | Frames a second |
|---|---|---|---|
| 64-bit Intel | 11_0 | 0 | 2,476 |
| 32-bit Intel | 11_0 | 0 | 2,315 |

Without the claims DXVK makes no device (`80004005`). The same small scene in Direct3D 9 here: about 1,400 to 1,550.

This is not something to use: a program that draws with a geometry shader or in wireframe would be told it can and then
fail. What it would take to be real: a Mac driver with geometry shaders (Mesa's KosmicKrisp has them for 27.0, expected
early 2027), a newer renderer protocol, and an answer for wireframe. Mesa 27.0 would also allow DXVK 3.

The trial's files are not in the repository (`build/dxvk/`).

### With a newer Mac driver (25 December 2026)

linoxs built KosmicKrisp by hand from Mesa with merge request !44928 (transform feedback, on a tree with geometry
shaders; how, in linoxs `docs/decisions/0014-gpu.md`). Neither is in a Mesa release yet. A copy of that build, chosen
with `LIBEROXS_GPU_DRIVER=/path/to/libvulkan_kosmickrisp.dylib`, and the normal renderer:

- OpenGL is **3.3** (compatibility profile) instead of 2.1, for Arm and both Intel kinds; OpenGL, Direct3D 9 and Vulkan
  test programs have no wrong pixels, at about the same speed. A known gap of that driver: `GL_PRIMITIVES_GENERATED`
  gives 0 without transform feedback running. Games and long runs were not tried.
- DXVK needs only two claims now, `fillModeNonSolid` and `VK_KHR_pipeline_library`. Direct3D 11 with a geometry shader
  draws correctly (2,200 to 2,500 frames a second). So of the two gaps above, only wireframe is left.

liberoxs does not use or build that driver by itself.

