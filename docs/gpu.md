# Drawing on the Mac's GPU

Windows programs get Vulkan 1.3 and OpenGL 2.1, drawn by the Mac's GPU. Direct3D is not on it yet. [V] is checked on this Mac (M4 Pro); [I] is from reading or judgement.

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
