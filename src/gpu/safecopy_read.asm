; safecopy.rs's copy of title memory in place: one `rep movsb`, and where a
; fault in it goes on (the vectored handler of src/gpu/safecopy_win.cpp moves
; a thread that faulted at larp_gpu_safecopy_at to larp_gpu_safecopy_fault).
; Names of their own: the Rust's routine (larp_read_in_place) may be linked
; beside this one.
;
; u32 larp_gpu_safecopy_read(u8* dst, const u8* src, usize len): 0 if done,
; 1 if a page faulted (part of dst may be written).

_TEXT SEGMENT

PUBLIC larp_gpu_safecopy_read
PUBLIC larp_gpu_safecopy_at
PUBLIC larp_gpu_safecopy_fault

ALIGN 16
larp_gpu_safecopy_read PROC FRAME
  push rdi
  .pushreg rdi
  push rsi
  .pushreg rsi
  .endprolog
  mov rdi, rcx
  mov rsi, rdx
  mov rcx, r8
larp_gpu_safecopy_at::
  rep movsb
  xor eax, eax
  pop rsi
  pop rdi
  ret
larp_gpu_safecopy_fault::
  mov eax, 1
  pop rsi
  pop rdi
  ret
larp_gpu_safecopy_read ENDP

_TEXT ENDS
END
