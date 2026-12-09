; ptr_sel_bitcast_fs (GPU-21): AIR v2.4 typed-pointer pattern emitted by SPIRV-Cross / Filament (Google Maps
; mtlb_0760..0772): `select` between two GEP offsets into a constant buffer (`AIR_VAL_PTR_SELECT`), followed by a
; pointer-to-pointer `bitcast` before `load`. Hand-written, MIT.

source_filename = "ptr_sel_bitcast_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @ptr_sel_bitcast_fs(ptr addrspace(2) readonly captures(none) dereferenceable(32) %ub) local_unnamed_addr {
  %tag_p = bitcast ptr addrspace(2) %ub to ptr addrspace(2)
  %tag = load i32, ptr addrspace(2) %tag_p, align 4
  %cond = icmp ne i32 %tag, 0
  %p0 = getelementptr inbounds i8, ptr addrspace(2) %ub, i64 16
  %p1 = getelementptr inbounds i8, ptr addrspace(2) %ub, i64 20
  %sel = select i1 %cond, ptr addrspace(2) %p0, ptr addrspace(2) %p1
  %bc = bitcast ptr addrspace(2) %sel to ptr addrspace(2)
  %x = load float, ptr addrspace(2) %bc, align 4
  %v0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %x, i32 0
  ret <4 x float> %v0
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @ptr_sel_bitcast_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 32, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Uniforms", !"air.arg_name", !"ub"}
