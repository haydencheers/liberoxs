# Drawing on the Mac's GPU

Windows programs, Arm and Intel, get Vulkan 1.3, OpenGL 3.3 and Direct3D 9 to 11, drawn by the Mac's GPU. Direct3D 12 is drawn by the processor, and so are Firefox's pages, but not their WebGL. VS Code and Microsoft Edge, made with Chromium, are on the GPU altogether. [V] is checked on this Mac (M4 Pro); [I] is from reading or judgement.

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
          KosmicKrisp (Vulkan on Metal; tools/kosmickrisp.sh) -> the GPU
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

**10 and 11** [V, 28 Dec 2026]: [DXVK](https://github.com/doitsujin/dxvk) 2.7.1, which draws them with Vulkan. Programs need nothing beside
them: it is on Windows' disk (`system32\dxvk`, `SysWOW64\dxvk`, and `system32\dxvk\arm64` for Arm programs), and LiberNT's own `dxgi`, `d3d11` and `d3d10core` hand over to it (patch 0065 and
`dll/directx/wine/dxgi/lxdxvk.c`). Once for each program, at its first use of DXGI, it is decided who draws. LiberNT's own software driver does when

- Vulkan does not reach the Mac's GPU, or the Mac's driver is Homebrew's, which lacks what DXVK needs;
- the program links to `d3d12.dll` (one that only looks for Direct3D 12 as it runs is told there is none, and mostly takes 11);
- `LIBEROXS_D3D=libernt` is set. That is the thing to try if a program draws wrongly or fails.

`tests/gpu/d3d11gpu.c` (a geometry shader, a wireframe, a compute shader, 300 triangles) and `tests/gpu/d3d10.c`, 640x480, no wrong pixels:

| Frames/s | Direct3D 11 | 10 | 10.1 |
|---|---|---|---|
| 64-bit Intel, GPU | 1,864 | 1,964 | 2,217 |
| 32-bit Intel, GPU | 1,395 | 1,266 | 1,320 |
| Arm, GPU | 1,956 | 2,372 | 2,281 |
| Arm, processor | 275 | 445 | 464 |

For Intel programs these are the files DXVK's makers publish; they publish none for Arm, so `tools/dxvk.sh` builds those from the same version's source, with two
lines changed for our compiler (`gpu/dxvk/clang.patch`).

![The demo: a sunset over hills, a golden knot, columns and a fountain of sparks](demo11.png)

`tests/gpu/demo11.cpp` is a demo with what games use, 1280x720: a shadow map, a tessellated ground, 253 instanced shapes, 4x multisampling in high range, 65,536 sparks moved
by a compute shader and drawn by a geometry shader, glow. 178 frames/s as an Arm, a 64-bit and a 32-bit Intel program, the same picture from all three (6 of 3.7 million
colour values differ by more than 2 of 255) [V, 28 Dec 2026]. LiberNT's software driver draws one frame a second of it, with the ground wrong (`upstream-bugs.md`).
To build and see it, in the liberoxs folder:

```sh
~/.local/opt/rosbe/llvm-mingw/bin/aarch64-w64-mingw32-clang++ -O2 -std=c++17 -w -static -s -o build/apps/demo11_aarch64.exe tests/gpu/demo11.cpp \
	-ld3d11 -ldxgi -ld3dcompiler -lgdi32 -ldxguid -luuid
tools/liberoxs --env NAME --share build/apps --screen 1600x900 --window 'M:\demo11_aarch64.exe'
```

A program by others: [Shadows](https://github.com/TheRealMJP/Shadows) v1.00 (64-bit Intel, 2016, MIT licence), unchanged, a power plant under a dozen kinds of shadows:
205 frames/s at 1280x720; 114 to 122 with a moving light, the depth range found by compute shaders and the GPU choosing what is drawn; the picture looked right
[V, 28 Dec 2026]. Its other kinds of shadows were not tried. It needed one function that LiberNT's `msvcr110.dll` lacked (patch 0067).

**A game:** [osu!](https://github.com/ppy/osu) 2026.1223.1-lazer (64-bit Intel, .NET 10, open source), unchanged, by its own installer: menus, choosing a song and playing
one with the game's autoplay, at 1600x900 and 120 frames/s, its own limit, with the GPU about an eighth to a third busy, with two processors as with four; music and sounds come through
[V, 28 Dec 2026]. Without a network and an account, with a song made for the test. Not tried: playing by hand, online play, skins, videos behind songs. Now and then a frame
took 60 to 250 ms, seen when something was shown for the first time. It needed patch 0068 and the size of a window reported (`upstream-bugs.md`).

The feature level is 11_0. The 32-bit Intel test stops at its compute shader when the processor draws, also with
LiberNT's own alone; why is not known.

**The Mac's driver** is a build of our own, `tools/kosmickrisp.sh`: Mesa's development version with merge request !44928 (transform feedback; the same as linoxs tried,
its `docs/decisions/0014-gpu.md`), and `gpu/kosmickrisp/wireframe.patch`, ours: Metal can draw the edges of triangles, the driver did not offer it. (Corners only, Vulkan's
third way, are drawn as edges too; Direct3D has no such thing.) `kstart` takes it when `build/kk/libvulkan_kosmickrisp.dylib` is there, else Homebrew's;
`LIBEROXS_GPU_DRIVER=/path` chooses another. Once a Mesa release has all of it, that will do.

**12, and 10 and 11 without DXVK** [V, 28 Dec 2026]: LiberNT's own runtime and its software drivers. Their frames go to a compositor, which does not run here, so
windows stayed black. Patch 0064 (`LIBEROXS_WRITE_WINDOW`) has them drawn into the window instead, by a way LiberNT has already. Pictures given to
DirectComposition are not shown, but for one simple case ("Browsers" below); and if the software graphics device is switched off, a Direct3D 12 program learns of it one frame late.

LiberNT also installs software Vulkan and OpenGL drivers now. Patch 0063 keeps ours in front of them, or programs would leave the GPU. The graphics comparison before and
after the update showed no slowdown [V].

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

- OpenGL is 3.3 with our own driver, 2.1 with Homebrew's. `GL_PRIMITIVES_GENERATED` gives 0 without transform feedback running.
- No `VK_EXT_custom_border_color`: some edges of textures may be the wrong colour. Zink says so once per program.
- A picture is copied twice on its way to the screen.
- Geometry shaders and transform feedback are imitated by the driver (Apple's GPUs have none), so they cost more than elsewhere.
- Clipping planes set without a shader (`glClipPlane`, old programs) cut nothing off. With a shader they do (`wgl_render`).

## Browsers

Firefox 162 for Arm, unchanged and with its sandbox on, has DXVK as other programs do, and its WebGL is drawn by the Mac's GPU. 1280x900, 4 processors, frames
by the page's own count, one or two runs each [V, 28 Dec 2026]:

| Page | LiberNT's software Direct3D | The Mac's GPU |
|---|---|---|
| Heavy 3D (WebGL, 400 steps for every pixel, 1000x560) | 4.6 frames/s | 60 |
| Light 3D (WebGL, 4,000 triangles) | 59 | 60 |
| A long page scrolling | 60 | 60 |
| A video in the page | 1 frame of about 200 dropped | the same |

- **Pages themselves** are still drawn by the processor ("WebRender (Software)" in `about:support`), and so is WebGL 2 refused: Firefox has the display's driver, LiberNT's
  "Basic Display Driver", on its list of those not to use. For WebGL 2, which many 3D sites want, set `webgl.force-enabled` to true in `about:config`: 60 frames/s
  on both pages. `gfx.webrender.all` changed nothing that could be seen.
- **Who may use the GPU:** `\\.\LxGpu` is open to users, also at low integrity. So a browser's helper processes (graphics, media) reach the GPU's driver and
  `lxrender`, as they do on Windows; the processes of pages do not (looked up for each of Firefox's processes).
- WebGL's pictures go to the window through memory: DXVK cannot share pictures between devices here (no `VK_KHR_external_memory_win32`). That was fast enough.
- Microsoft's library for window frames, which Firefox brings along, keeps LiberNT's Direct3D (`dxgi/lxdxvk.c`).
- 8 of 8 starts, menu, maximised, full screen, a second window: right. Not tried: Firefox for Intel, real 3D sites, hours of use.

### Programs made with Chromium

Tried with one, Visual Studio Code 1.151.1 for Arm (Electron), unchanged and with its sandbox on [V, 28 Dec 2026]. Before patch 0070 its window stayed empty. Now it
works and is drawn by the Mac's GPU, WebGL 2 too, with no setting to change. The same two pages in it, one to three runs each:

| Page | LiberNT's software Direct3D | The Mac's GPU |
|---|---|---|
| Heavy 3D | 4.3 to 4.6 frames/s | 60 |
| Light 3D | 57 to 59 | 58 to 60 |

Right by its pictures: menus, typing in a file, the terminal inside it, several windows, another program's window in front and gone again. Not tried: Chrome,
other Electron programs, VS Code for Intel, extensions from its shop, signing in, hours of use.

- **DirectComposition** hands pictures to a compositor, and none runs here. LiberNT's `dcomp.dll` said yes all the same, so Chromium's windows stayed empty. Now it says
  "not available" to programs, and Chromium draws into its window (`dcomp/device.c`). Windows' own files and Microsoft's library for window frames still get it;
  `LIBEROXS_DCOMP=1` gives it to all, for LiberNT's tests. Patch 0069 meant to refuse a part of this, but was never switched on for that library.
- **Without a GPU** (no graphics on this Windows, `--disable-gpu`, or "hardware acceleration" off) Chromium stops if it is refused. So the one thing it does then works: a
  single swap chain at the root of a window is drawn into that window. It gets LiberNT's software device for it, whatever the other devices are. `tests/gpu/swcomp.cpp` does the same.
- **A window in front** of one drawn by the GPU was painted over, if another program's; true of every GPU program, not of browsers only. Fixed in our driver
  (`gpu/venus/include/lxwinsize.h`; [upstream-bugs.md](upstream-bugs.md)); `tests/gpu/d3d11gpu.c` looks.

**Microsoft Edge** 159.0.4402.78 for Arm, **unpacked by hand** into `C:\Program Files (x86)\Microsoft\Edge\Application`, unchanged and with its sandbox on [V, 28 Dec 2026]:
the same two pages at 60 frames/s each, against 4.5 (heavy) and 56 (light) with LiberNT's software Direct3D. By its pictures the first-run screen, the menu, a new tab, typing in the
address bar and a second window are right.

- **Its own installer does not work**, so there is no ordinary way to get Edge yet. Its 32-bit update service crashes as it starts the real installer, which gives up with 0x800706BA
  (1603 from the .msi). Looked at, not solved, left there by the owner's choice: [upstream-bugs.md](upstream-bugs.md). Firefox's and VS Code's Arm versions are the browsers and editors to use.
- Its pages stayed grey before patch 0071: they run locked down, and might not read `Program Files (x86)`. From a folder of one's own, such as `C:\edge`, they still
  may not, unless "ALL APPLICATION PACKAGES" and "ALL RESTRICTED APPLICATION PACKAGES" are allowed to read it.
- Not tried: the network (it had none), real sites, signing in, updates, video, hours of use. A helper of its own, `cookie_exporter`, stops itself at each start; nothing was seen to come of it.

## How Direct3D 11 got here

A trial on 25 December 2026 put DXVK beside a test program and claimed three things Homebrew's driver lacks: it drew, but a program using them would have failed.
The newer driver has geometry shaders; wireframe was ours to add; the third, `VK_KHR_pipeline_library`, does nothing by itself and is now offered by the driver.
DXVK 3 would want a newer renderer protocol.
