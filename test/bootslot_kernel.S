/* A stand-in for the kernel in test/bootslot_test.py: a Multiboot 2 image
 * that writes its command line to COM1 and ends QEMU (isa-debug-exit). */
        .section .mb, "a"
        .align 8
hdr:    .long 0xE85250D6, 0, hdrend - hdr, -(0xE85250D6 + hdrend - hdr)
        .long 0, 8                              /* the end tag */
hdrend:
        .text
        .code32
        .globl _start
_start: mov     $stack, %esp
        lea     8(%ebx), %esi                   /* the first tag */
1:      mov     (%esi), %eax
        test    %eax, %eax
        jz      4f
        cmp     $1, %eax                        /* the command line */
        je      2f
        mov     4(%esi), %ecx
        lea     7(%esi, %ecx), %esi
        and     $-8, %esi
        jmp     1b
2:      add     $8, %esi
        mov     $prefix, %edi
        call    puts
        mov     %esi, %edi
        call    puts
        mov     $suffix, %edi
        call    puts
4:      mov     $0x10, %al
        out     %al, $0xf4
5:      hlt
        jmp     5b

puts:   mov     (%edi), %cl
        test    %cl, %cl
        jz      7f
        mov     $0x3fd, %dx
6:      in      %dx, %al
        test    $0x20, %al
        jz      6b
        mov     $0x3f8, %dx
        mov     %cl, %al
        out     %al, %dx
        inc     %edi
        jmp     puts
7:      ret
prefix: .asciz  "\nstarted <"
suffix: .asciz  ">\n"
        .bss
        .skip   4096
stack:
        .section .note.GNU-stack, "", @progbits
