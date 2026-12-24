# Faster OpenCL on the base M4 Mac mini

`aurora-opencl-m4.patch` changes Aurora's OpenCL driver (Mesa, branch `aurora-wip`, commit `c76997b0`). It is not in the installer and has not been sent to Aurora. Tested only on a base M4 (G16G) on 2026-12-23.

| Change | Before | After |
|---|---|---|
| Dependent small jobs go to the GPU together instead of one at a time | 29 µs per job | 5 µs per job |
| `sin` and `cos` use Aurora's exact version instead of the slow general one | 3.9 G/s | 28.7 G/s |
| The processor may cache OpenCL memory, so it reads results back faster | | |

Geekbench 7.1 OpenCL score on the mini:

| Driver | Score |
|---|---|
| Installed (`27.0.0~devel.202612231440`) | 22,577 and 22,604 |
| Commit `c76997b0`, unchanged | 24,210 (one run) |
| Commit `c76997b0` with this patch | 29,675 and 29,614 |

For comparison, one public result for an M4 MacBook Air on macOS is 33,841 (Geekbench 7.0).

## Build

    docker build -t aurora-opencl .
    docker run --rm aurora-opencl cat /libRusticlOpenCL.so > aurora-opencl.so

## Use it for one program

This leaves the installed driver alone. It needs the same Debian libraries as Aurora's `mesa-opencl-icd` package.

    echo /full/path/aurora-opencl.so > test.icd
    OCL_ICD_VENDORS=/full/path/test.icd RUSTICL_ENABLE=aurora clinfo

## Tests

Build each one with `gcc -O2 -w NAME.c -o NAME -lOpenCL -lm`.

- `speed.c`: memory, small jobs, counting, math functions and images.
- `correctness.c`: random chains of dependent jobs, compared with the processor's results. Arguments: seconds, seed, steps to skip. On macOS, skip the fill step (`0x40`), which gives wrong results under Apple's driver.
- `accuracy.c`: error of the math functions, next to the OpenCL limit.

## Known gaps

- Reading an *image* back is still slow (about 2 GB/s; 32 GB/s with `AURORA_MESA_DEBUG=nowc`).
- `exp`, `log` and heavy shared counting are still slower than on macOS.
