# Third-party code and licenses

The root [MIT license](LICENSE) applies to original osx64 code and documentation.
It does not replace licenses or copyright notices on incorporated third-party
code. Keep those notices when redistributing the source, binaries, images, or
SDK. Where an upstream project offers several licenses, the choice below is
for osx64's use of that component; the upstream files retain their notices.

| Component | Location | License and notice |
| --- | --- | --- |
| newlib | `toolchain/newlib/src-4.6.0/`; `usr/newlib/` contains the osx64 port | Multiple upstream licenses, generally permissive; consult `toolchain/newlib/src-4.6.0/COPYING*` and `usr/newlib/COPYING.NEWLIB` for individual files. |
| dash | `usr/sh/vendor/dash/` | Primarily BSD 3-Clause; retain `usr/sh/vendor/dash/COPYING` and individual file notices. The tree also contains a GPL-licensed build-time `mksignames.c`, which is not linked into `/bin/sh`. |
| sbase | `usr/sbase/vendor/` | MIT and individual file notices; see `usr/sbase/vendor/LICENSE`. |
| Lua | `usr/lua/` | MIT; see `usr/lua/LICENSE`. |
| GNU Unifont 18.0.02 | `usr/font/unifont-18.0.02.hex.gz`; compact BMP font generated for the image | SIL Open Font License 1.1; see `usr/font/OFL-1.1.txt`. |
| Unicode 18.0 width and FAT case data | `usr/font/EastAsianWidth-18.0.0.txt`, `usr/font/DerivedGeneralCategory-18.0.0.txt`, generated `usr/include/uwidth.h`; generated `src/fs/fat_case.c` from `UnicodeData.txt` | Unicode License v3; see `docs/licenses/Unicode-3.0.txt`. |
| TinySSH and cryptoint | `usr/ssh/vendor/tinyssh/` | The upstream licenses offer an MIT option; see `LICENSE.md`, `cryptoint/LICENSE`, and individual file notices. |
| Mbed TLS | `usr/tls/vendor/mbedtls/` | Apache-2.0 option of `Apache-2.0 OR GPL-2.0-or-later`; see `usr/tls/vendor/mbedtls/LICENSE` and bundled third-party notices. |
| miniz | `usr/osctl/vendor/miniz/`; used by `usr/gzip/` | MIT; see `usr/osctl/vendor/miniz/LICENSE`. |
| XZ Utils | `usr/xzdec/vendor/xz-5.8.1.tar.xz` | `xzdec` and liblzma are 0BSD; the complete source archive has files under other licenses. See its `COPYING*` files. The binary image includes `usr/xzdec/COPYING.0BSD`. |
| GNU patch | `usr/patch/vendor/patch-2.8.tar.xz` | GPL-3.0-or-later; see the archive's `COPYING` and `README`, also extracted as `usr/patch/COPYING` and `README.UPSTREAM` for the binary image. Distributing this program requires complying with its GPL terms; it is not relicensed by osx64's MIT license. |
| Native toolchain sources | Fetched by `toolchain/native/get-srcs.sh`; osx64 patches in `toolchain/native/patches/` | GCC, binutils, GNU Make, GRUB, and other fetched packages retain their own licenses. Patches that include upstream code or context must be distributed with the applicable upstream notices. See `toolchain/native/SOURCES.md` and each source package. |
| ASIX host driver patch | `host/8570p/asix/` | The patch is against upstream files marked `GPL-2.0`; see the pinned upstream commit and build notes in that directory. |

The OS and bundled command-line programs are separate executables. A GPL
program included in a system image does not, merely by being distributed
alongside the kernel, change the license of original kernel code. Its own
distribution obligations still apply. When preparing a release image or SDK,
include the notices and source or source offer required by each component.
