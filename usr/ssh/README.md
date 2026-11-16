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

The server is still under development. The default image currently includes
only `ssh-keygen`, which generates a host key on the target's persistent disk.
The target design is one root account, Ed25519 public-key authentication,
one SSH session, and a persistent host key. No password authentication is
planned. Local processes all run with the OS's existing privilege model;
this port does not pretend to provide Unix UID isolation.
