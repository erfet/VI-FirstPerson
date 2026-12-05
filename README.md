# VI-FirstPerson

![VI-FirstPerson](banner.png)

**First person and an adjustable field of view for GTA VI on PC.** A `dxgi.dll`
proxy, so it does not care which runtime loads the game.

- Confirmed on **Darner** (a VIctory-NVIDIA fork) and on **cnf / larp**
- Game build: Xbox Series **v1.0.2.1** only

The first-person camera is not added by this mod. It is already in the game, and
on a console build it only turns up by accident. All this does is ask for it, and
scale the view angle on the way to the screen.

- **F6** first person on and off
- **numpad + / -** wider and narrower, x1.00 to x3.00, separately for first and
  third person
- a caption flashes up with the multiplier and the horizontal angle in degrees
- the dark gradient around the picture goes away while first person is on
- keys, limits and every part of it are set in an ini next to the game

Nothing is installed in the game's input path, no runtime API is used and no game
file is touched. It is a DXGI proxy plus a few patches in memory, so it does not
care which runtime loads the title.

## What it needs

| | |
|---|---|
| Game build | Xbox Series **v1.0.2.1** — PE timestamp `1794606036`, image size `0x0B06D000` |
| Runtimes | tested on **Darner** (a VIctory-NVIDIA fork) and **cnf / larp**; nothing in it is specific to either, so others that load the same build have a fair chance. If you try one, say how it went |
| Windows | 64-bit, with `dxgi.dll` loadable from the game folder |

The build is checked before anything is patched. On any other build the dll
forwards DXGI and changes nothing — it will not guess at addresses it was not
written for. The log says so in as many words.

## Installing

1. Put `dxgi.dll` in the folder the game executable is in.
2. Start the game. `vi-firstperson.ini` and `vi-firstperson.log` appear next to
   the dll on the first run.
3. Press F6.

If **VI-Ultrawide** is installed, this replaces it: both want to be the
`dxgi.dll` next to the game, so only one of them can be there.

To uninstall, delete the dll.

## The ini

Written out on the first run, and re-read for `[fov]` every few seconds, so the
two multipliers can be edited while the game runs. Everything else is read once
at startup. A note in brackets after a value is ignored by the reader, so the
file can be annotated freely.

```ini
[fov]
first_person = 1.40
third_person = 1.00
raw_ceiling = 75 (Any angle arriving above this is the mod's own output coming back round)

[screen]
no_dark_edges = 1 (vignette effect remover)

[keys]
toggle = F6 (F1-F24, a letter, NUM+, HOME, MOUSE4, 0x75; commas for more than one key)
wider = NUM+
narrower = NUM-
start_in_first_person = 0

[debug]
camera = 1
fov = 1
overlay = 1
trace_fov = 0 (Writes down every move of the game's own view angle)
dump = F7 (writes the camera object to the log)
```

| Key | Default | What it does |
|---|---|---|
| `fov` / `first_person` | `1.40` | how much wider than the game's own first-person view, 1.00 to 3.00 |
| `fov` / `third_person` | `1.00` | the same for third person; 1.00 leaves it exactly as the game has it |
| `fov` / `raw_ceiling` | `75` | an angle arriving wider than this is taken for this mod's own output coming back, and is left alone. Raise it if a genuinely wide camera of the game's own is being missed |
| `screen` / `no_dark_edges` | `1` | take the dark gradient off the edges of the picture while first person is on. `0` leaves the game's own look alone at all times |
| `keys` / `toggle` | `F6` | first person on and off |
| `keys` / `wider` | `NUM+` | widen the view |
| `keys` / `narrower` | `NUM-` | narrow the view |
| `keys` / `start_in_first_person` | `0` | `1` starts the game already in first person |
| `debug` / `camera` | `1` | `0` leaves the camera code alone, so only the FOV part runs |
| `debug` / `fov` | `1` | `0` leaves the FOV code alone, so only first person runs |
| `debug` / `overlay` | `1` | `0` turns the caption off |
| `debug` / `trace_fov` | `0` | `1` writes down every move of the game's own view angle, and every angle a guard turns away. Noisy; for working out why a view jumped |
| `debug` / `dump` | `F7` | writes the camera object to the log, for working out a new build |

The four `debug` switches are there to find which part a host does not get on
with: turn them off one at a time until the problem goes away, and the log says
which one was carrying it.

### Key names

`toggle`, `wider`, `narrower` and `dump` all take any of:

| | |
|---|---|
| Function keys | `F1` … `F24` |
| Letters, digits | `A` … `Z`, `0` … `9` — a digit means that key on the main row |
| Number pad | `NUM+` `NUM-` `NUM*` `NUM/` `NUM.`, `NUM0` … `NUM9` |
| Navigation | `HOME` `END` `INSERT` `DELETE` `PGUP` `PGDN` `UP` `DOWN` `LEFT` `RIGHT` |
| Others | `TAB` `SPACE` `ENTER` `BACKSPACE` `ESC` `CAPSLOCK` `SCROLLLOCK` `PAUSE` |
| Mouse | `MOUSE3` `MOUSE4` `MOUSE5` |
| Main row punctuation | `+` `-` `=` `,` `.` `[` `]` `;` `'` `/` `\` `` ` `` |
| Raw code | `0x01` … `0xFF`, hexadecimal with the `0x` — for a key with no name above |

Case and spacing do not matter. Commas bind up to four keys to one action:
`wider = NUM+, +` makes both plus keys widen. A note in brackets has to come
after every key on the line, because the note is cut off before the commas are
read. An unreadable name is written to the log and the default stands in — it is
never guessed at. A plain decimal number is **not** a raw code: `7` is the 7 key,
and `117` is refused as ambiguous. Use `0x75`.

## How it works

**First person.** The camera controller is caught by a patch on the call to its
update function, which hands over the object. Writing mode 2 to the requested
field at `+0xA8` every tick asks the game for its own first-person camera; the
previous request is put back when F6 goes off.

**Field of view.** The store that puts the view angle into the camera frame is
hooked, and the angle is scaled through the tangent, the way a field of view has
to be scaled — `atan(tan(fov / 2) * s) * 2` — so the centre of the picture keeps
its proportions instead of stretching.

**Only the angle that reaches the screen is touched.** This one is worth spelling
out, because it took a while to find. The game builds several camera frames per
tick, and its camera eases towards its target, starting each frame from whatever
the frame it is working on holds. Write a widened angle into those working frames
and the next tick eases from this mod's own output, so the view walks away from
itself — worst while firing, when the camera moves fastest. The frame that goes to
the screen is the one the game does not read back, so that is the only one written.

**Guards.** A feedback guard remains as a backstop, in case a future build or host
does read the final angle back: the angles handed out are remembered with the tick
they were handed out on, and one coming back inside about 320 ms is passed straight
through. Age is the only thing that separates this mod's output from the game's own
— by value they are indistinguishable, and the multiplier that produced it is no
help, because it slides in steps and an echo arrives tagged with a multiplier that
has already moved on.

**The caption** is a layered window above the game, drawn with GDI into
premultiplied BGRA. It is kept hidden until there is something to say: a visible
window over the game, even one pixel across, takes the game out of independent
flip, and a host presenting with `DXGI_PRESENT_ALLOW_TEARING` then shows nothing at
all. While the caption is up the tearing flag is dropped on that present alone, so
variable refresh is kept for everything else.

**The dark edges** go by pointing the post-processing loads at a table of this
mod's own, which mirrors the game's gradient globals with the strengths zeroed.
Everything else the game computes is untouched, and the game's own table is put
back the moment first person goes off.

**Reading memory.** Every read of the game's memory goes through
`ReadProcessMemory` rather than a raw pointer. VIctory-NVIDIA forks reprotect
pages on other threads while this is running, and a raw read ends the process.

## Known limits

- One game build. The RVAs are fixed and the build is checked; anything else is
  left alone.
- Cut scenes and the game's own camera changes come through at the multiplier in
  force, which can make a scripted wide shot wider than it was meant to be.
- The caption costs variable refresh for the frames it is on screen, and nothing
  more.
- `raw_ceiling` is a blunt instrument: an angle the game genuinely asks for above
  it is not widened.

## Building

MSVC is preferred. Antivirus heuristics have a habit of flagging MinGW-built
proxy dlls — VI-Ultrawide ran into exactly that and moved to MSVC in v0.1.4.

```
cmake -S . -B build -A x64
cmake --build build --config Release
```

MinGW works too:

```
x86_64-w64-mingw32-g++ -std=c++20 -O2 -mcx16 -shared -static-libgcc \
    -static-libstdc++ -s -o dxgi.dll src/main.cpp -lkernel32 -luser32 -lgdi32
```

`-mcx16` is needed: the patches are swapped in with a 16-byte compare-exchange so
the game never sees half an instruction.

## Tests

```
test/run.sh
```

Plain host programs, no Windows needed. Each one lifts a piece of logic out of
`src/main.cpp` and drives it with the traffic that broke it:

| | |
|---|---|
| `age_guard` | the feedback guard, against both ways it can fail at once — an echo that must be recognised, and an old entry that must be forgotten. Runs the two earlier designs alongside to show each failing one of them |
| `ini_roundtrip` | the key press to ini and back round trip, with a reader one write behind, as the profile API is |
| `keynames` | every key name, the comma splitting, notes in brackets, and what the numeric readers make of an annotated value |
| `skip_ring` | the lock-free ring the FOV filter leaves turned-away angles in for the log |

## Credits

The build facts and several of the techniques come from other people's published
work, reused under MIT. See [THIRD_PARTY.md](THIRD_PARTY.md) — in short,
**ChuangHoward902** (gta6-fov-wheel, no-dark-edges), **ZiZc3** for finding the
game's built-in first person, and **OverkillLabs3** for the dark screen edges.

## Licence

MIT. See [LICENSE](LICENSE).

This contains no game files, no console SDK code or headers, and nothing from the
VIctory runtime or its forks. It only names them to say what it runs with.
