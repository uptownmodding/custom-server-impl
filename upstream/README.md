# CoD4X baseline

`apx-cod4x-build-source.zip` is the APX pool-patched CoD4X source based on
upstream revision `ddd65fce1a1093017bad2dbb6840d75d11c0d56f`. The archive
retains the original build sources, dependency sources, and license
notices. The files are copied byte-for-byte from the local APX archive
identified in the server README.

The standalone build archive omits `tools/cod4_dasm/`, the legacy NASM
installer, and the prebuilt screenshot utility. CoD4X builds with the
pinned toolchain provided by `build-server.ps1`.
