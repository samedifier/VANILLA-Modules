# libopus 1.5.2 in VANILLA AUDIO

Source: https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz
(SHA-256 65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1). License: BSD-3-Clause, see COPYING.

Used only for the Windows build (`./compile.sh windows`): built once with CMake + mingw-w64 into `opus-build-windows/`
and linked statically into `vanilla_audio.dll`. The Linux build links the system libopus as before.

Removed from the release tarball (not needed for this build; the neural features DRED / OSCE / deep PLC are off):
- `dnn/*_data.c` (model weights, ~16 MB), `dnn/torch/`, `dnn/training_tf2/`
- `doc/`, `tests/`, `m4/`, autotools files (`configure`, `ltmain.sh`, `aclocal.m4`, `Makefile.in`)
- demo / test programs (`*_demo.c`, `opus_compare.c`, `dnn/write_lpcnet_weights.c`, `celt/tests/`, `silk/tests/`,
  `test-driver`, `cmake/RunTest.cmake`), the meson and plain Makefile builds, the remaining autotools helpers
  (`config.guess`, `config.sub`, `depcomp`, `install-sh`, `missing`, `compile`, `config.h.in`, `opus.m4`,
  `opus-uninstalled.pc.in`) and `NEWS`, `ChangeLog`, `INSTALL`, `cmake/README.md`, `dnn/README.md`.
  `Makefile.am` and `configure.ac` stay: the CMake build reads its source list and version from them.

No source file was changed.
