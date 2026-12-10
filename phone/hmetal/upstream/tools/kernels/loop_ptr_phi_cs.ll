; GPU-24 regression test: loop-carried device pointer phi across a back-edge
; (pattern used by MPS cnnConvArray_* to advance the weight pointer across kernel rows).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define void @loop_ptr_phi_cs(ptr addrspace(1) readonly %in, ptr addrspace(1) %out, ptr addrspace(2) readonly %nptr, i32 %tid) {
entry:
  %n = load i32, ptr addrspace(2) %nptr, align 4
  %cond0 = icmp sgt i32 %n, 0
  br i1 %cond0, label %loop, label %exit

loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %sum.next, %loop ]
  %p = phi ptr addrspace(1) [ %in, %entry ], [ %p.next, %loop ]
  %v = load float, ptr addrspace(1) %p, align 4
  %sum.next = fadd float %sum, %v
  %p.next = getelementptr inbounds float, ptr addrspace(1) %p, i64 4
  %i.next = add nuw nsw i32 %i, 1
  %more = icmp slt i32 %i.next, %n
  br i1 %more, label %loop, label %exit

exit:
  %res = phi float [ 0.0, %entry ], [ %sum.next, %loop ]
  %dst = getelementptr inbounds float, ptr addrspace(1) %out, i32 %tid
  store float %res, ptr addrspace(1) %dst, align 4
  ret void
}

!air.kernel = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!0 = !{ptr @loop_ptr_phi_cs, !3, !4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 2, i32 4, i32 0}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"nptr"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
