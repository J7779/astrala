# Licence texts for MSYS2 packages that install none

`deploy/windows/package.sh` ships the licence texts of every DLL (and the OCR data) it bundles into the Windows build,
taken from each MSYS2 CLANG64 package's `share/licenses/<package>/`. The packages listed here install no licence file,
so their texts are kept in this folder, one folder per package (the package name without `mingw-w64-clang-x86_64-`):
the project's own `COPYING` / `LICENSE` / `NOTICE` files from its upstream repository, or, for projects under a GNU
licence or Apache-2.0 that only carry the standard text, that standard text.

When a new DLL is bundled and `package.sh` stops with "licence texts missing", add its package's texts here.
