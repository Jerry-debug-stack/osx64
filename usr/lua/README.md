# Lua on osx64

`vendor/` contains the unmodified Lua 5.4.9 core sources and headers from
`https://www.lua.org/ftp/lua-5.4.9.tar.gz` (SHA-256
`2335b6c582a52654f94612bf10d2f4672805d05329aa6568b1d8cd9e5c6fb8e6`).
The Lua license is in `LICENSE` and is installed at
`/root/os/licenses/lua-LICENSE` (or `/run/os/licenses/lua-LICENSE` for a PXE
user bundle). The upstream auxiliary, I/O, OS, package and
debug libraries are not linked.

The executable runs `lua script.lua` or reads one line at a time from standard
input. An interactive terminal shows `lua> `; each line is a separate chunk,
so multiline functions and loops belong in a script file. The script is read
from the filesystem at execution time, without rebuilding the image.

The small built-in library provides `print`, `type`, `tostring`, `tonumber`,
`assert`, `error`, `next`, `pairs`, `ipairs`, `string.len`, `string.sub`, literal
`string.find`, and `table.insert`. Lua's own expressions, control flow,
functions, strings and tables come from the upstream core. There is no module
loader or dynamic library support.

`osx.read(path)` returns a byte string, or `nil, message`; it accepts up to
8 MiB. `osx.write(path, data)` truncates or creates the file and returns the
number of bytes written, or `nil, message`. It reports a short write as an
error; the portion already written remains in the file. Use `sync` when the
data must reach storage. `osx.listdir(path)` returns an array of entry names,
or `nil, message`. `osx.run(command, ...)` searches the inherited `PATH`,
forks, executes a program without Shell parsing, waits, and returns its exit
status, or `nil, message` if setup fails. This OS passes arguments without an
`argv[0]` slot to user programs; `osx.run` follows that convention.
`osx.exit([status])` exits a script or the interactive interpreter; use it to
leave `lua>`, because this OS terminal does not currently implement a Ctrl-D
EOF control character.

`compat.c` and `jump.asm` supply only the C runtime symbols needed by Lua's
core. They use the C locale and x86-64 floating point instructions. Number
printing is a compact 14-significant-digit implementation, not a correctly
rounded general-purpose `printf`; this limits display precision but does not
change Lua's stored binary number values. Literal conversion is also local to
this executable; common decimal and hexadecimal forms are supported, but the
full C99 conversion edge cases have not been audited. Lua errors use `_setjmp`/`longjmp`
to unwind to `lua_pcall` without process-wide signal handling.
