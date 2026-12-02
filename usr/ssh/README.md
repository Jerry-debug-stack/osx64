# TinySSH port

The code in `vendor/tinyssh` comes from TinySSH release `20261101`
(commit `6a60c2aac18da9035a7401316789d6f4df7e295f`),
<https://github.com/janmojzis/tinyssh/tree/20261101>. Its license is copied to
`vendor/tinyssh/LICENSE.md`. The imported C files are the server core from
upstream's `OBJLIB`, excluding the makekey and printkey command implementations.
The headers are the upstream top-level and `cryptoint` headers. The `has*.h`
files are explicit osx64 build configuration, rather than host-generated
feature probes. Upstream files remain unmodified so that port changes are
visible in this directory.

The default image includes `ssh-keygen`, which generates a host key on the
target's persistent disk, and enables `sshd` at boot. For a new installation,
run `ssh-keygen` once and place the client's OpenSSH-format Ed25519 public key
in `/etc/ssh/authorized_keys` before starting the service. From the
client, connect with `ssh -tt root@<target-ip>`. For a non-interactive command,
use `ssh root@<target-ip> 'command'`; it runs through `/bin/sh -c` without a
PTY. The host key is retained on
the target disk; do not regenerate it during an ordinary update. The service
waits for the network address at boot and restarts after an unexpected exit.

The server supports one root account, Ed25519 public-key authentication and
up to eight simultaneous sessions. Interactive sessions open `/dev/ptmx` to
claim separate numbered PTYs; remote commands use pipes so stdout and stderr
stay distinct, stdin EOF reaches the command, and the SSH exit status reflects
the command's exit code. Excess connections are closed. It does not offer
passwords, SFTP, forwarding or rekey. Initial terminal
dimensions are stored in the PTY and window-change requests update it with
`TIOCSWINSZ`; a missing dimension falls back to 80x25. SSH environment
requests (including `TERM`) are still ignored. A session is closed after one
hour; the initial handshake has a one-minute deadline.
Local processes all run with the OS's privilege model; this port does not
pretend to provide Unix UID isolation.
