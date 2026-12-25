// bionic entry points that differ between wasm (own implementation) and native debugging (kernel)
    .text
    .macro FN name
    .globl \name
    .type \name,%function
    .balign 4
\name:
    .cfi_startproc
    .endm
    .macro END name
    .cfi_endproc
    .size \name,.-\name
    .endm

FN __bionic_clone
    adrp x9, crw_native
    ldr w9, [x9, :lo12:crw_native]
    cbz w9, crw_clone
    stp x5, x6, [x1, #-16]!
    mov x6, x1
    mov x8, #220
    // kernel order: flags, stack, ptid, tls, ctid
    svc #0
    cbz x0, 1f
    ret
1:  mov x29, #0
    mov x30, #0
    ldp x0, x1, [sp], #16
    b __start_thread
END __bionic_clone

FN _exit_with_stack_teardown
    adrp x9, crw_native
    ldr w9, [x9, :lo12:crw_native]
    cbz w9, crw_exit_stack
    stp x0, x1, [sp, #-16]!
    bl crw_thread_cache_release
    ldp x0, x1, [sp], #16
    mov x8, #215
    svc #0
    mov x0, #0
    mov x8, #93
    svc #0
END _exit_with_stack_teardown

// joinable threads: like bionic's, but hands the malloc cache on
FN __exit
    bl crw_thread_cache_release
    mov x0, #0
    mov x8, #93
    svc #0
END __exit
