# dacite

An experimental PS5 research emulator written in C.

dacite is a from-scratch user-mode HLE emulator targeting the PlayStation 5's
FreeBSD-based OS environment. It loads PS5 ELF/PRX binaries, resolves NID-based
symbol imports, and stubs enough of the system libraries (libkernel, libSceGnm,
libSceVideoOut, libSceAudioOut, libScePad, …) to boot homebrew and watch how
far commercial titles get. GPU commands are translated to Vulkan. It is a
learning and reverse-engineering project, not a playable emulator.

## Status

| area | state |
| --- | --- |
| ELF/PRX loader, NID linker, TLS | working |
| libkernel (threads, mutexes, sema, eventflag, mmap, fs) | partial, ~200 syscalls |
| libSceGnm / AGC (PM4 command buffer) | partial |
| Vulkan GPU — shader translator, tiling, rendering | early, draws geometry |
| libSceVideoOut (flip queue, display) | working |
| libSceAudioOut | basic mixing |
| libScePad (DualSense input) | working |
| libSceHttp | stub, logged |
| libc (malloc, string, stdio) | partial |
| guest thread scheduler | working |

## Build

Requires a C compiler (gcc or clang), Make, and the Vulkan SDK.

```bash
make                         # builds build/dacite
make tests                   # unit tests
```

## Usage

```bash
dacite <eboot.bin|pkg_dir>
```

Place a decrypted `eboot.bin` or extracted fake-pkg directory and run it.
Missing HLE stubs are logged at runtime so you can see what needs implementing
next.

## Layout

```
src/core     ELF loader, NID linker, TLS, guest threads, entry point
src/gpu      PM4 command processor, shader translator, tiling, Vulkan renderer
src/hle      high-level emulation of PS5 system libraries
src/util     SHA-1, NID helper
tests        unit tests + guest homebrew programs
tools        eboot builder, register definition generator
homebrew     sample fake-pkg directory
```

## Legal

dacite contains no Sony code, firmware, keys or game data, and does not decrypt
anything. You need your own legally obtained, already-decrypted files.
PlayStation is a trademark of Sony Interactive Entertainment; this project is
not affiliated with it.

## License

Source-available — view and study only. See [LICENSE](LICENSE).
