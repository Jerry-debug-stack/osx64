# osx64 agent notes

## QEMU and KVM

The development host has working KVM. On 2026-12-01, `/dev/kvm` was present
outside the command sandbox and `qemu-system-x86_64 -accel kvm -cpu host`
started successfully. The default command sandbox can hide `/dev/kvm` and
even show a reduced group list. Do not interpret either observation as proof
that the host lacks KVM.

For a QEMU test that needs KVM, run the command with `sandbox_permissions:
"require_escalated"` and a narrowly scoped justification. If that access is
rejected, report that KVM access was unavailable to the current tool session;
do not claim KVM is absent from the host. Use TCG only when the test supports
it; some osx64 tests require a TSC-deadline timer and cannot use TCG.
