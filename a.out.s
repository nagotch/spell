.intel_syntax noprefix
.data
.balign 8
L1:
  .quad 0
  .quad 0
.balign 8
L2:
  .quad L1 + 16
.balign 8
L3:
  .quad 1
  .quad 1
  .byte 48
.balign 8
L4:
  .quad L3 + 16
.balign 8
L5:
  .quad 4
  .quad 4
  .byte 116, 114, 117, 101
.balign 8
L6:
  .quad L5 + 16
.balign 8
L7:
  .quad 5
  .quad 5
  .byte 102, 97, 108, 115, 101
.balign 8
L8:
  .quad L7 + 16
.balign 8
L9:
  .quad 1
  .quad 1
  .byte 32
.balign 8
L10:
  .quad L9 + 16
.balign 8
L11:
  .quad 3
  .quad 3
  .byte 105, 110, 102
.balign 8
L12:
  .quad L11 + 16
.balign 8
L13:
  .quad 4
  .quad 4
  .byte 45, 105, 110, 102
.balign 8
L14:
  .quad L13 + 16
.balign 8
L15:
  .quad 43
  .quad 43
  .byte 227, 130, 168, 227, 131, 169, 227, 131, 188, 58, 32, 48, 32, 227, 129, 174, 233, 128, 134, 229, 133, 131, 227, 129, 175, 229, 173, 152, 229, 156, 168, 227, 129, 151, 227, 129, 190, 227, 129, 155, 227, 130, 147
.balign 8
L16:
  .quad L15 + 16
.balign 8
L17:
  .quad 48
  .quad 48
  .byte 227, 130, 168, 227, 131, 169, 227, 131, 188, 58, 32, 229, 136, 134, 230, 175, 141, 227, 129, 140, 48, 227, 129, 174, 229, 136, 134, 230, 149, 176, 227, 129, 175, 228, 189, 156, 227, 130, 140, 227, 129, 190, 227, 129, 155, 227, 130, 147
.balign 8
L18:
  .quad L17 + 16
.balign 8
L19:
  .quad 53
  .quad 53
  .byte 227, 130, 168, 227, 131, 169, 227, 131, 188, 58, 32, 229, 136, 134, 230, 149, 176, 227, 129, 174, 230, 188, 148, 231, 174, 151, 227, 129, 140, 230, 161, 129, 227, 129, 130, 227, 129, 181, 227, 130, 140, 227, 129, 151, 227, 129, 190, 227, 129, 151, 227, 129, 159
.balign 8
L20:
  .quad L19 + 16
.balign 8
L21:
  .quad 68
  .quad 68
  .byte 227, 130, 168, 227, 131, 169, 227, 131, 188, 58, 32, 100, 101, 99, 105, 109, 97, 108, 32, 227, 129, 174, 230, 161, 129, 230, 149, 176, 227, 129, 175, 48, 228, 187, 165, 228, 184, 138, 227, 129, 167, 227, 129, 170, 227, 129, 145, 227, 130, 140, 227, 129, 176, 227, 129, 170, 227, 130, 138, 227, 129, 190, 227, 129, 155, 227, 130, 147
.balign 8
L22:
  .quad L21 + 16
.balign 8
L23:
  .quad 1
  .quad 1
  .byte 46
.balign 8
L24:
  .quad L23 + 16
.balign 8
L25:
  .quad 1
  .quad 1
  .byte 45
.balign 8
L26:
  .quad L25 + 16
.balign 8
L27:
  .quad 1
  .quad 1
  .byte 47
.balign 8
L28:
  .quad L27 + 16
.balign 8
L29:
  .quad 3
  .quad 3
  .byte 89, 101, 115
.balign 8
L30:
  .quad L29 + 16
.balign 8
L31:
  .quad 2
  .quad 2
  .byte 78, 111
.balign 8
L32:
  .quad L31 + 16
.bss
L33:
  .zero 8
L34:
  .zero 8
L35:
  .zero 8
L36:
  .zero 8
spell_g_a:
  .zero 16
spell_g_g:
  .zero 16
spell_g___stdin_ready:
  .zero 8
spell_g___stdin_len:
  .zero 8
spell_g___stdin_pos:
  .zero 8
spell_g___stdin_buf:
  .zero 8
spell_g___frac_min:
  .zero 8
spell_g___frac_max:
  .zero 8
spell_g_DIR8:
  .zero 8
spell_g_DIR4:
  .zero 8
spell_g___char_strs_ready:
  .zero 8
spell_g___char_strs:
  .zero 8
.text
.global __spell_prelude_init
__spell_prelude_init:
  cmp qword ptr [rip + L36], 0
  je .L37
  ret
.L37:
  mov qword ptr [rip + L36], 1
  push rbp
  mov rbp, rsp
  sub rsp, 160
  mov rdi, 16
  call malloc
  mov rcx, 0
  mov [rax], rcx
  mov [rax+8], rcx
  add rax, 16
  push rax
  mov rdi, [rip + spell_g___char_strs]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov [rip + spell_g___char_strs], rax
  mov rax, 1
  cmp rax, 0
  sete al
  movzb rax, al
  mov [rip + spell_g___char_strs_ready], rax
  mov rdi, 48
  call malloc
  mov rcx, 4
  mov [rax], rcx
  mov [rax+8], rcx
  add rax, 16
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  mov rsi, 1
  mov rdx, 0
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+0], rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  mov rsi, 0
  mov rdx, 1
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+8], rax
  mov rax, 0
  sub rax, 1
  push rax
  mov rax, 0
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  pop rdx
  pop rsi
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+16], rax
  push 0
  mov rax, 0
  sub rax, 1
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  pop rdx
  pop rsi
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+24], rax
  pop rax
  push rax
  mov rdi, [rip + spell_g_DIR4]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov [rip + spell_g_DIR4], rax
  mov rdi, 80
  call malloc
  mov rcx, 8
  mov [rax], rcx
  mov [rax+8], rcx
  add rax, 16
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  mov rsi, 1
  mov rdx, 0
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+0], rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  mov rsi, 1
  mov rdx, 1
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+8], rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  mov rsi, 0
  mov rdx, 1
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+16], rax
  mov rax, 0
  sub rax, 1
  push rax
  mov rax, 1
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  pop rdx
  pop rsi
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+24], rax
  mov rax, 0
  sub rax, 1
  push rax
  mov rax, 0
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  pop rdx
  pop rsi
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+32], rax
  mov rax, 0
  sub rax, 1
  push rax
  mov rax, 0
  sub rax, 1
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  pop rdx
  pop rsi
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+40], rax
  push 0
  mov rax, 0
  sub rax, 1
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  pop rdx
  pop rsi
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+48], rax
  push 1
  mov rax, 0
  sub rax, 1
  push rax
  mov rdi, 1
  mov rsi, 16
  sub rsp, 8
  call calloc
  add rsp, 8
  mov rdi, rax
  pop rdx
  pop rsi
  mov [rdi + 0], rsi
  mov [rdi + 8], rdx
  mov rax, rdi
  mov rcx, [rsp]
  mov [rcx+56], rax
  pop rax
  push rax
  mov rdi, [rip + spell_g_DIR8]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov [rip + spell_g_DIR8], rax
  mov rax, 9223372036854775807
  mov [rip + spell_g___frac_max], rax
  push 0
  mov rax, 9223372036854775807
  mov rcx, rax
  pop rax
  sub rax, rcx
  sub rax, 1
  mov [rip + spell_g___frac_min], rax
  mov rdi, 16
  call malloc
  mov rcx, 0
  mov [rax], rcx
  mov [rax+8], rcx
  add rax, 16
  push rax
  mov rdi, [rip + spell_g___stdin_buf]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov [rip + spell_g___stdin_buf], rax
  mov rax, 0
  mov [rip + spell_g___stdin_pos], rax
  mov rax, 0
  mov [rip + spell_g___stdin_len], rax
  mov rax, 1
  cmp rax, 0
  sete al
  movzb rax, al
  mov [rip + spell_g___stdin_ready], rax
  mov rax, 0
  mov rsp, rbp
  pop rbp
  ret
.global class$str.__init__
class$str.__init__:
  push rbp
  mov rbp, rsp
  sub rsp, 16
  mov [rbp-8], rdi
  mov [rbp-16], rsi
  mov rax, [rbp-16]
  mov rdi, rax
  mov rsi, 0
  mov rdx, 1
  call __rt_spell_copy_array
  push rax
  mov rax, [rbp-8]
  add rax, 0
  pop rdi
  push rdi
  push rax
  mov rdi, [rax]
  mov rsi, 0
  call __rt_spell_free_array
  pop rax
  pop rdi
  mov [rax], rdi
  mov rax, rdi
  mov rax, 0
  mov rsp, rbp
  pop rbp
  ret
.global class$int.__str__
class$int.__str__:
  push rbp
  mov rbp, rsp
  sub rsp, 256
  mov [rbp-216], rbx
  mov [rbp-224], r12
  mov [rbp-232], r13
  mov [rbp-240], r14
  mov [rbp-248], r15
  mov [rbp-8], rdi
  mov qword ptr [rbp-128], 0
  mov qword ptr [rbp-56], 0
  mov qword ptr [rbp-200], 0
  mov rax, [rbp-8]
  mov r12, rax
  mov rax, r12
  cmp rax, 0
  sete al
  movzb rax, al
  cmp rax, 0
  je .L38
  mov rdi, 17
  call malloc
  mov rcx, 1
  mov [rax], rcx
  mov [rax+8], rcx
  add rax, 16
  push rax
  mov rax, 48
  mov rcx, [rsp]
  mov byte ptr [rcx+0], al
  pop rax
  mov [rbp-200], rax
  lea rax, [rip + L4]
  push rax
  mov rdi, [rbp-200]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  mov qword ptr [rbp-200], 0
  mov rdi, [rbp-128]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  mov rdi, [rbp-56]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  mov rdi, [rbp-200]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov rbx, [rbp-216]
  mov r12, [rbp-224]
  mov r13, [rbp-232]
  mov r14, [rbp-240]
  mov r15, [rbp-248]
  mov rsp, rbp
  pop rbp
  ret
  push rax
  mov rdi, [rbp-200]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  mov qword ptr [rbp-200], 0
  pop rax
  jmp .L39
.L38:
  mov rax, 0
.L39:
  mov rax, 0
  mov [rbp-48], rax
  mov rax, r12
  cmp rax, 0
  setl al
  movzb rax, al
  cmp rax, 0
  je .L40
  mov rax, 1
  mov [rbp-48], rax
  jmp .L41
.L40:
  mov rax, 0
.L41:
  push 0
  mov rax, 20
  cmp rax, 0
  jge .L42
  mov rax, 0
.L42:
  push rax
  add rax, 16
  mov rdi, rax
  mov rdi, rax
  call malloc
  pop rcx
  mov [rax], rcx
  mov [rax+8], rcx
  pop rsi
  add rax, 16
  push rax
  mov rdx, rax
.L43:
  cmp rcx, 0
  je .L44
  mov byte ptr [rdx], sil
  add rdx, 1
  sub rcx, 1
  jmp .L43
.L44:
  pop rax
  push rax
  mov rdi, [rbp-56]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov [rbp-56], rax
  mov rax, 0
  mov rbx, rax
.L45:
.L46:
  mov rax, r12
  cmp rax, 0
  setne al
  movzb rax, al
  cmp rax, 0
  je .L54
  mov rax, r12
  mov rdi, 10
  cqo
  idiv rdi
  test rdx, rdx
  je .L47
  mov rcx, rdx
  xor rcx, rdi
  jns .L47
  add rdx, rdi
.L47:
  mov rax, rdx
  mov r13, rax
  mov rax, r12
  mov rdi, 10
  cqo
  idiv rdi
  test rdx, rdx
  je .L48
  mov rcx, rdx
  xor rcx, rdi
  jns .L48
  sub rax, 1
.L48:
  mov r14, rax
  mov rax, r12
  cmp rax, 0
  setl al
  movzb rax, al
  cmp rax, 0
  je .L49
  mov rax, r13
  cmp rax, 0
  setne al
  movzb rax, al
  cmp rax, 0
  je .L49
  mov rax, 1
  jmp .L50
.L49:
  mov rax, 0
.L50:
  cmp rax, 0
  je .L51
  mov rax, 10
  sub rax, r13
  mov r13, rax
  mov rax, r14
  add rax, 1
  mov r14, rax
  jmp .L52
.L51:
  mov rax, 0
.L52:
  mov rax, 48
  add rax, r13
  push rax
  mov rax, [rbp-56]
  push rax
  mov rax, rbx
  mov rdi, rax
  pop rax
  mov rcx, [rax-8]
  test rdi, rdi
  jns .L53
  add rdi, rcx
.L53:
  cmp rdi, rcx
  jae __rt_spell_index_error
  add rax, rdi
  pop rdi
  mov byte ptr [rax], dil
  mov rax, rdi
  mov rax, r14
  mov r12, rax
  mov rax, rbx
  add rax, 1
  mov rbx, rax
  jmp .L45
.L54:
  mov rax, 0
  push 0
  mov rax, rbx
  add rax, [rbp-48]
  cmp rax, 0
  jge .L55
  mov rax, 0
.L55:
  push rax
  add rax, 16
  mov rdi, rax
  mov rdi, rax
  call malloc
  pop rcx
  mov [rax], rcx
  mov [rax+8], rcx
  pop rsi
  add rax, 16
  push rax
  mov rdx, rax
.L56:
  cmp rcx, 0
  je .L57
  mov byte ptr [rdx], sil
  add rdx, 1
  sub rcx, 1
  jmp .L56
.L57:
  pop rax
  push rax
  mov rdi, [rbp-128]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov [rbp-128], rax
  mov rax, 0
  mov r15, rax
  mov rax, [rbp-48]
  cmp rax, 1
  sete al
  movzb rax, al
  cmp rax, 0
  je .L58
  push 45
  mov rax, [rbp-128]
  push rax
  push 0
  pop rdi
  pop rax
  mov rcx, [rax-8]
  cmp rdi, rcx
  jge __rt_spell_index_error
  add rax, rdi
  pop rdi
  mov byte ptr [rax], dil
  mov rax, rdi
  mov rax, 1
  mov r15, rax
  jmp .L59
.L58:
  mov rax, 0
.L59:
.L60:
.L61:
  mov rax, 0
  cmp rax, rbx
  setl al
  movzb rax, al
  cmp rax, 0
  je .L64
  mov rax, rbx
  sub rax, 1
  mov rbx, rax
  mov rax, [rbp-56]
  push rax
  mov rax, rbx
  mov rdi, rax
  pop rax
  mov rcx, [rax-8]
  test rdi, rdi
  jns .L62
  add rdi, rcx
.L62:
  cmp rdi, rcx
  jae __rt_spell_index_error
  add rax, rdi
  movzx rax, byte ptr [rax]
  push rax
  mov rax, [rbp-128]
  push rax
  mov rax, r15
  mov rdi, rax
  pop rax
  mov rcx, [rax-8]
  test rdi, rdi
  jns .L63
  add rdi, rcx
.L63:
  cmp rdi, rcx
  jae __rt_spell_index_error
  add rax, rdi
  pop rdi
  mov byte ptr [rax], dil
  mov rax, rdi
  mov rax, r15
  add rax, 1
  mov r15, rax
  jmp .L60
.L64:
  mov rax, 0
  mov rdi, 1
  mov rsi, 8
  call calloc
  mov rdi, rax
  mov rsi, [rbp-128]
  push rdi
  sub rsp, 8
  call class$str.__init__
  add rsp, 8
  pop rax
  push rax
  mov rdi, [rbp-128]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  mov rdi, [rbp-56]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  mov rdi, [rbp-200]
  mov rsi, 0
  sub rsp, 8
  call __rt_spell_free_array
  add rsp, 8
  pop rax
  mov rbx, [rbp-216]
  mov r12, [rbp-224]
  mov r13, [rbp-232]
  mov r14, [rbp-240]
  mov r15, [rbp-248]
  mov rsp, rbp
  pop rbp
  ret
.global class$Pos2.__init__
class$Pos2.__init__:
  push rbp
  mov rbp, rsp
  sub rsp, 32
  mov [rbp-8], rdi
  mov [rbp-16], rsi
  mov [rbp-24], rdx
  mov rax, [rbp-16]
  push rax
  mov rax, [rbp-8]
  add rax, 0
  pop rdi
  mov [rax], rdi
  mov rax, rdi
  mov rax, [rbp-24]
  push rax
  mov rax, [rbp-8]
  add rax, 8
  pop rdi
  mov [rax], rdi
  mov rax, rdi
  mov rax, 0
  mov rsp, rbp
  pop rbp
  ret
.global spell_f_print_str
spell_f_print_str:
  push rbp
  mov rbp, rsp
  sub rsp, 80
  mov [rbp-56], rbx
  mov [rbp-64], r12
  mov [rbp-72], r13
  mov [rbp-8], rdi
  mov rax, [rbp-8]
  mov rax, [rax + 0]
  mov r12, rax
  mov rax, 0
  mov rbx, rax
.L65:
.L66:
  mov rax, rbx
  push rax
  mov rax, r12
  mov rax, [rax-8]
  mov rcx, rax
  pop rax
  cmp rax, rcx
  setl al
  movzb rax, al
  cmp rax, 0
  je .L67
  mov rax, r12
  push rax
  mov rax, rbx
  mov rdi, rax
  pop rax
  add rax, rdi
  movzx rax, byte ptr [rax]
  mov r13, rax
  mov rax, rbx
  add rax, 1
  mov rbx, rax
  mov rdi, r13
  call putchar
  movsxd rax, eax
  jmp .L65
.L67:
  mov rax, 0
  mov rax, 0
  mov rbx, [rbp-56]
  mov r12, [rbp-64]
  mov r13, [rbp-72]
  mov rsp, rbp
  pop rbp
  ret
.global spell_f___println
spell_f___println:
  push rbp
  mov rbp, rsp
  sub rsp, 16
  mov [rbp-8], rdi
  mov rdi, [rbp-8]
  call spell_f_print_str
  mov rdi, 10
  call putchar
  movsxd rax, eax
  mov rax, 0
  mov rsp, rbp
  pop rbp
  ret
.global main
main:
  mov [rip + L33], rdi
  mov [rip + L34], rsi
  push rbp
  mov rbp, rsp
  sub rsp, 64
  call __spell_prelude_init
  lea rax, [rbp-32]
  push rax
  mov rax, 1
  mov rcx, [rsp]
  mov [rcx + 0], rax
  mov rax, 2
  mov rcx, [rsp]
  mov [rcx + 8], rax
  pop rax
  mov rdi, rax
  lea rax, [rip + spell_g_g]
  mov rcx, [rdi + 0]
  mov [rax + 0], rcx
  mov rcx, [rdi + 8]
  mov [rax + 8], rcx
  call spell_f_f
  mov [rbp-64], rax
  mov [rbp-56], rdx
  lea rax, [rbp-64]
  mov rdi, rax
  lea rax, [rip + spell_g_a]
  mov rcx, [rdi + 0]
  mov [rax + 0], rcx
  mov rcx, [rdi + 8]
  mov [rax + 8], rcx
  lea rax, [rbp-48]
  push rax
  mov rax, 3
  mov rcx, [rsp]
  mov [rcx + 0], rax
  mov rax, 4
  mov rcx, [rsp]
  mov [rcx + 8], rax
  pop rax
  mov rdi, rax
  lea rax, [rip + spell_g_g]
  mov rcx, [rdi + 0]
  mov [rax + 0], rcx
  mov rcx, [rdi + 8]
  mov [rax + 8], rcx
  lea rax, [rip + spell_g_a]
  mov rax, [rax + 0]
  mov rdi, rax
  call class$int.__str__
  mov rdi, rax
  call spell_f___println
  mov rax, 0
  mov rsp, rbp
  pop rbp
  ret
.global spell_f_f
spell_f_f:
  push rbp
  mov rbp, rsp
  sub rsp, 16
  lea rax, [rip + spell_g_g]
  mov rdx, [rax + 8]
  mov rax, [rax + 0]
  mov rsp, rbp
  pop rbp
  ret
__rt_spell_copy_array:
  push rbp
  mov rbp, rsp
  push rbx
  push r12
  push r13
  push r14
  push r15
  sub rsp, 8
  mov rbx, rdi
  mov r15, rsi
  mov [rsp], rdx
  mov r12, [rdi-8]
  cmp r15, 0
  jne .L68
  cmp qword ptr [rsp], 0
  je .L68
  lea rdi, [r12+16]
  jmp .L69
.L68:
  lea rdi, [r12+2]
  imul rdi, 8
.L69:
  call malloc
  mov r13, rax
  mov [r13], r12
  mov [r13+8], r12
  cmp r15, 0
  jne .L71
  cmp qword ptr [rsp], 0
  je .L71
  xor rcx, rcx
.L70:
  cmp rcx, r12
  jae .L73
  movzx rdx, byte ptr [rbx+rcx]
  mov byte ptr [r13+rcx+16], dl
  inc rcx
  jmp .L70
.L71:
  xor rcx, rcx
.L72:
  cmp rcx, r12
  jae .L73
  mov rdx, [rbx+rcx*8]
  mov [r13+rcx*8+16], rdx
  inc rcx
  jmp .L72
.L73:
  cmp r15, 0
  je .L75
  xor r14, r14
.L74:
  cmp r14, r12
  jae .L75
  mov rdi, [r13+r14*8+16]
  mov rsi, r15
  sub rsi, 1
  mov rdx, [rsp]
  call __rt_spell_copy_array
  mov [r13+r14*8+16], rax
  inc r14
  jmp .L74
.L75:
  lea rax, [r13+16]
  add rsp, 8
  pop r15
  pop r14
  pop r13
  pop r12
  pop rbx
  pop rbp
  ret
__rt_spell_free_array:
  test rdi, rdi
  jne .L76
  ret
.L76:
  push rbp
  mov rbp, rsp
  push rbx
  push r12
  push r13
  push r14
  push r15
  sub rsp, 8
  mov rbx, rdi
  mov r15, rsi
  mov r12, [rdi-8]
  cmp r15, 0
  je .L78
  xor r14, r14
.L77:
  cmp r14, r12
  jae .L78
  mov rdi, [rbx+r14*8]
  mov rsi, r15
  sub rsi, 1
  call __rt_spell_free_array
  inc r14
  jmp .L77
.L78:
  lea rdi, [rbx-16]
  call free
  add rsp, 8
  pop r15
  pop r14
  pop r13
  pop r12
  pop rbx
  pop rbp
  ret
__rt_spell_index_error:
  and rsp, -16
  mov rdi, 2
  lea rsi, [rip + L79]
  mov rdx, 39
  call write
  mov rdi, 1
  call exit
L79:
  .byte 227, 130, 168, 227, 131, 169, 227, 131, 188, 58, 32, 230, 183, 187, 227, 129, 136, 229, 173, 151, 227, 129, 140, 231, 175, 132, 229, 155, 178, 229, 164, 150, 227, 129, 167, 227, 129, 153, 10
.section .note.GNU-stack,"",@progbits
