#!/bin/sh
# Answer GRUB Autoconf probes without a target Python interpreter. Python
# code generation is performed in prepare-native-source.sh on the host.
[ "${1:-}" = -c ] || {
    echo 'GRUB tried to run a Python generator on osx64' >&2
    exit 1
}
case "${2:-}" in
    *sys.hexversion*) exit 0 ;;
    *sys.version_info*) echo 3.11 ;;
    *sys.platform*) echo osx64 ;;
    *gentpl.GROUPS*)
        : "${GRUB_GENERATED_DIR:?}"
        cat "$GRUB_GENERATED_DIR/platforms-pci.txt"
        ;;
    *sysconfig.get_path*|*distutils*)
        echo /opt/osx64-grub/2.16/lib/python3.11/site-packages
        ;;
    *) echo 'Unsupported GRUB configure Python probe' >&2; exit 1 ;;
esac
