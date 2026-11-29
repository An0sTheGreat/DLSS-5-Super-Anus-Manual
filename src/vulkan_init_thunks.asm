option casemap:none

; NGX identifies the calling application from the init call's return address, so the Vulkan
; init exports must not be wrapped by a C++ frame: the driver would see this add-on instead of
; the game and reject DLSS for whitelisted titles (CreateFeature -> FAIL_PlatformError).
; Each thunk records the register and stack arguments, then tail-jumps to NGX with the game's
; return address untouched. The private NR snippet is initialised later from the record.

EXTERN g_vk_init_capture:QWORD          ; [0] = variant, [1..11] = arguments
EXTERN g_vk_original_init_ext2:QWORD
EXTERN g_vk_original_init_project:QWORD
EXTERN g_vk_original_init_project_ext:QWORD

PUBLIC vk_init_ext2_thunk
PUBLIC vk_init_project_thunk
PUBLIC vk_init_project_ext_thunk

.code

CAPTURE MACRO variant
    mov qword ptr [g_vk_init_capture+8], rcx
    mov qword ptr [g_vk_init_capture+16], rdx
    mov qword ptr [g_vk_init_capture+24], r8
    mov qword ptr [g_vk_init_capture+32], r9
    mov rax, qword ptr [rsp+28h]
    mov qword ptr [g_vk_init_capture+40], rax
    mov rax, qword ptr [rsp+30h]
    mov qword ptr [g_vk_init_capture+48], rax
    mov rax, qword ptr [rsp+38h]
    mov qword ptr [g_vk_init_capture+56], rax
    mov rax, qword ptr [rsp+40h]
    mov qword ptr [g_vk_init_capture+64], rax
    mov rax, qword ptr [rsp+48h]
    mov qword ptr [g_vk_init_capture+72], rax
    mov rax, qword ptr [rsp+50h]
    mov qword ptr [g_vk_init_capture+80], rax
    mov rax, qword ptr [rsp+58h]
    mov qword ptr [g_vk_init_capture+88], rax
    mov qword ptr [g_vk_init_capture], variant
ENDM

vk_init_ext2_thunk PROC
    CAPTURE 2
    jmp qword ptr [g_vk_original_init_ext2]
vk_init_ext2_thunk ENDP

vk_init_project_thunk PROC
    CAPTURE 4
    jmp qword ptr [g_vk_original_init_project]
vk_init_project_thunk ENDP

vk_init_project_ext_thunk PROC
    CAPTURE 3
    jmp qword ptr [g_vk_original_init_project_ext]
vk_init_project_ext_thunk ENDP

; D3D12 NGX core Init: same return-address rule. Record only the device (third register
; argument, or the fifth argument on the stack for Init_ProjectID) in an 8-entry ring and
; tail-jump; the DX12 snippet bridge classifies recorded devices later.
EXTERN g_d3d12_init_devices:QWORD
EXTERN g_d3d12_init_count:QWORD
EXTERN g_d3d12_original_init:QWORD
EXTERN g_d3d12_original_init_ext:QWORD
EXTERN g_d3d12_original_init_project:QWORD

PUBLIC d3d12_init_thunk
PUBLIC d3d12_init_ext_thunk
PUBLIC d3d12_init_project_thunk

.code

RECORD_DEVICE MACRO source
    mov r10, qword ptr [g_d3d12_init_count]
    and r10, 7
    lea r11, g_d3d12_init_devices
    mov qword ptr [r11+r10*8], source
    lock inc qword ptr [g_d3d12_init_count]
ENDM

d3d12_init_thunk PROC
    RECORD_DEVICE r8
    jmp qword ptr [g_d3d12_original_init]
d3d12_init_thunk ENDP

d3d12_init_ext_thunk PROC
    RECORD_DEVICE r8
    jmp qword ptr [g_d3d12_original_init_ext]
d3d12_init_ext_thunk ENDP

d3d12_init_project_thunk PROC
    mov rax, qword ptr [rsp+28h]
    RECORD_DEVICE rax
    jmp qword ptr [g_d3d12_original_init_project]
d3d12_init_project_thunk ENDP

END
