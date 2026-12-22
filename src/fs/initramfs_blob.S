.section .rodata
.align 8
.globl _initramfs_start
.globl _initramfs_end
_initramfs_start:
    .incbin "build/initramfs.tar"
_initramfs_end:
