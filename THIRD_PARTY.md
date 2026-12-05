# Third-party credits

## gta6-fov-wheel (MIT) - https://github.com/ChuangHoward902/gta6-fov-wheel

The build facts and the hook technique used here were published in that project
and are reused under its MIT licence:

- the title's PE timestamp and image size used to identify the build
- the camera-controller field offsets (+0x98 mode, +0x9C previous, +0xA4
  override, +0xA8 requested) and that mode 2 is first person
- the call-site, camera-update, frame-FOV-store and final-FOV-getter RVAs
- the capture stub, the int3 code-cave search, the atomic rel32 and 16-byte
  swaps, and the FOV hook body that calls a filter before the original store

That project credits **ZiZc3** (https://github.com/ZiZc3) for the finding that
the game has a built-in first-person mode and for showing how to switch it on a
console build.

Copyright (c) ChuangHoward902, MIT Licence. A copy of the MIT licence text ships
with that repository.

## VI-Ultrawide (https://github.com/outcome/VI-Ultrawide)

No code is taken from it. Two things were learned from its changelog and applied
here independently:

- read the game's memory with `ReadProcessMemory` rather than raw pointers,
  because VIctory-NVIDIA forks (Darner) reprotect pages on other threads during
  a scan and a raw read ends the process with 0xc0000005 (its v0.1.6 fix)
- the set of DXGI exports a proxy has to forward, including
  `CreateDXGIFactoryInternal` and `DXGIDeclareAdapterRemovalSupport`

## What this project is not

It contains no game files, no code or headers from any console SDK, and nothing
from the VIctory runtime or its forks. It only names them to say what it runs
with.

## no-dark-edges (MIT) - https://github.com/ChuangHoward902/no-dark-edges

The dark screen-edge removal reuses that project's findings under its MIT
licence: the RVAs of the seven post-processing loads, the gradient globals at
RVA 0xAB49820, the table offsets that are overridden, and the method - point the
loads at a table of one's own that mirrors the globals with the strengths zeroed,
written with the game's other threads paused.

That project credits **OverkillLabs3** (https://github.com/OverkillLabs3) for
researching the dark screen edges on a console build.

Copyright (c) ChuangHoward902, MIT Licence.

Here it is driven by first person rather than running on its own, and it reads
the globals with ReadProcessMemory rather than a raw pointer.
