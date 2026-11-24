; Standard .init/.fini epilogue for target GCC's crtbegin/crtend.
section .init
    pop rbp
    ret

section .fini
    pop rbp
    ret
