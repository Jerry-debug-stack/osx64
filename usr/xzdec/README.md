# xzdec for osx64

The vendored archive is upstream XZ Utils 5.8.1 (`xz-5.8.1.tar.xz`,
SHA-256 `0b54f79df85912504de0b14aec7971e3f964491af1812d83447005807513cd9e`).
Its upstream licenses and notices are inside the archive. The package builds
`xzdec` and liblzma against the repository's newlib ABI; all generated files
stay under ignored `target/build/`.

`xzdec -cd archive.tar.xz > archive.tar` streams decompression. `tar -xJf`
uses `xzdec` automatically. This package does not provide an xz encoder or
other XZ Utils commands. The build disables threads, shared libraries, NLS,
and the full `xz` command to keep the target program small. Source archives
are hash checked before building.
