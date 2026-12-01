# DOSember Intro 2026

A cracktro-style DOS intro made for [DOSember 2026](https://dosember.com). It runs in VGA mode 13h: a logo slides in over a twinkling starfield, a sine-wave text scroller runs along the bottom, and an XM module plays through a Sound Blaster or Gravis UltraSound.

It is written in C, built with DJGPP, and runs in 32-bit protected mode under CWSDPMI. The minimum is a 386 with VGA, but a 486 or better is recommended.

Music: "caroline in neon hot pants" by joule and ko0x.

## Running it

Copy the contents of `DCDIST.zip` to a directory on the DOS machine and run `MAIN.EXE` from that directory. `CWSDPMI.EXE` must sit next to `MAIN.EXE` (it's in the zip), and the program loads its files from the `assets` folder in the current directory. Press any key to exit.

The sound card is found from the environment:

| Card | Variable | Example |
|---|---|---|
| Sound Blaster (any, SB 1.x to SB16/AWE) | `BLASTER` | `SET BLASTER=A220 I5 D1 H5 T6` |
| Gravis UltraSound | `ULTRASND` | `SET ULTRASND=240,1,1,5,5` |

If only `ULTRASND` is set, the GUS is tried first. Otherwise the Sound Blaster is tried first, falling back to the GUS. Without `BLASTER`, the SB driver scans ports 210h to 260h.

### Command-line options

Options are case-insensitive and start with `/` or `-`.

| Option | Effect |
|---|---|
| `/debug` | Append system and sound diagnostics to `DEBUG.LOG` |
| `/sb`, `/gus` | Force a sound driver instead of auto-detecting |
| `/compat` | Drive any Sound Blaster with plain DSP 2.01 commands (8-bit, max 22050 Hz) |
| `/rate:N` | Mixing rate in Hz, 4000 to 44100 (default 22050, or 11025 on a 386) |
| `/nopoll` | Mix only from the SB interrupt, not also from the main loop |
| `/gusio` | Upload GUS samples with port I/O instead of DMA |
| `/silent` | Play the music at volume 0, to check whether noise comes from the card |
| `/nosound` | Run the intro without touching the sound card |
| `/lowio` | Idle between frames with a memory spin loop instead of constant clock-port reads |

### Test batch files

Both batch files are in the zip, and each appends every run to `DEBUG.LOG`.

- `SNDTEST.BAT`: runs the intro four ways (default, `/compat`, `/rate:11025`, both) to find a working Sound Blaster setup.
- `PICOSB.BAT`: static test for cards in SB mode (`/nosound`, `/nosound /lowio`, `/lowio`).

## Building

To simplify cross-compiling on modern hardware, I recommend Visual Studio Code (or a compatible fork) and the dos-dev extension found [here](https://marketplace.visualstudio.com/items?itemName=badlogicgames.dos-dev). This is how I developed it on my modern PC. For testing I just used an FTP server to copy the files to real hardware.

You need:

- A DJGPP cross-compiler (gcc 12) with a CMake toolchain file, plus Ninja. The VS Code settings expect them under `~/.dos/` (`~/.dos/toolchain-djgpp.cmake`, `~/.dos/ninja`, `~/.dos/djgpp/`).
- The libmikmod 3.3.13 headers (`mikmod.h`) installed in the DJGPP include path. The library itself is in `libs/`.
- Optionally, DOSBox-X in `~/.dos/dosbox-x/` for the run and debug configurations.

```sh
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=~/.dos/toolchain-djgpp.cmake -DCMAKE_MAKE_PROGRAM=~/.dos/ninja -B build
cmake --build build                  # build/main.exe, copies assets/ next to it
cmake --build build --target dist    # build/DCDIST.zip, ready to copy to a DOS machine
```

The zip name comes from the `DIST_NAME` cache variable (default `DCDIST`).

In VS Code with the CMake Tools extension, select the `djgpp` kit. Then use **DOS run target** to build and run in DOSBox-X, or **DOS debug target** to attach GDB to the DOSBox-X instance on `localhost:5123`. For debugging, uncomment `#define GDB_IMPLEMENTATION` in `src/main.c`, which enables the GDB stub in `src/gdbstub.h`.

## Project layout

```
src/main.c        video mode, logo, starfield, scroller, main loop, options
src/sound.c       sound card detection and setup on top of libmikmod
src/dbglog.c      DEBUG.LOG writer and system information (CPU, DOS, DPMI, EMS, PIC)
src/gdbstub.h     GDB remote stub for debugging under DOSBox-X
assets/           dclogo6.bmp (8-bit logo and palette), music.xm, scroll.txt (scroller text),
                  test.txt (printed on exit)
extras/           test batch files and CWSDPMI
libs/             patched libmikmod.a, the original, and the patch
dos_logs/         DEBUG.LOG files from real test machines
```

The frame loop draws to a 64,000-byte back buffer in RAM and copies it to VRAM once a frame. It then spends the rest of the 1/60 s frame calling `MikMod_Update` and topping up the sound buffer. Scrolling speed is based on elapsed time, so it is the same on slow and fast CPUs.

## Sound notes

Fixes on top of stock libmikmod:

- **PnP Sound Blasters set to different resources than `BLASTER` says.** On SB16-class cards (DSP 4.xx), `src/sound.c` reads the card's real IRQ and DMA channels from mixer registers 80h/81h and uses them instead of `BLASTER`.
- **IRQ 2.** On an AT, IRQ 2 arrives as IRQ 9. `BLASTER` `I2` is mapped to IRQ 9 in `src/sound.c`, and `libs/libmikmod.a` has a patched `dosgus.o` that does the same for the GUS (see `libs/libmikmod-gus-irq9.patch`; `libmikmod.a.orig` is the stock build). If libmikmod is ever upgraded, reapply the patch.
- **No interrupt.** When the SB interrupt never arrives, the main loop mixes the sound itself and acknowledges the card, so the music keeps playing. Use `/nopoll` to turn this off.
- **Muted mixers.** Master and voice volumes left at zero (common after Windows) are raised.
- **Ctrl-C** ends the intro like any other key, so the sound card's interrupt is always unhooked before exit.

`src/sound.c` reads libmikmod's internal `sb` and `gus` state through structs that copy the library's private headers. Check those structs again if the library changes.

### Known issues

- **PicoGUS 2.0 (486DX4-100):** in SB mode it buzzes, although it sounds fine in Doom. In GUS mode the machine locks up after the driver starts. Under investigation; see `dos_logs/DEBUG_PicoGUS.LOG`.

## Credits

- Music: joule and ko0x, "caroline in neon hot pants"
- [libmikmod](https://mikmod.sourceforge.net/) 3.3.13 (LGPL)
- CWSDPMI by Charles W. Sandmann, shipped with its documentation as its licence requires
- `src/gdbstub.h` from the [dos-dev](https://marketplace.visualstudio.com/items?itemName=badlogicgames.dos-dev) template by Mario Zechner (MIT)

## License

The code is under the MIT License; see [LICENSE](LICENSE). The music is not covered by it and belongs to its authors. libmikmod is under the LGPL ([COPYING.LIB](COPYING.LIB)). `LICENSE` lists every third-party component and its terms, and both files are included in the release zip.
