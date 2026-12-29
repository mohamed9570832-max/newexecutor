; RobRush direct syscall stub — MASM, x64 only.
;
; Windows x64 syscall ABI:
;   arg1 = r10 (moved from rcx by the stub)
;   arg2 = rdx
;   arg3 = r8
;   arg4 = r9
;   arg5 = [rsp+28h]  (32 bytes shadow + 8 return address = 28h)
;   arg6 = [rsp+30h]
;   arg7 = [rsp+38h]
;   arg8 = [rsp+40h]
;   arg9 = [rsp+48h]
;   arg10= [rsp+50h]
;   arg11= [rsp+58h]
;
; The C++ wrapper Invoke() always forwards 11 argument slots (unused ones
; are null) and passes the SSN as the 12th parameter, so the SSN always
; lands at [rsp+60h]. Keeping a fixed 12-parameter layout lets one stub
; service every NT function we call regardless of its real arity.
;   SSN  = eax

.code

public RobRushSyscallDirect

RobRushSyscallDirect proc
    mov     r10, rcx
    mov     eax, dword ptr [rsp+60h]
    syscall
    ret
RobRushSyscallDirect endp

end
