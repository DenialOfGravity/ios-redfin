; struct_phi_fs (GPU-21): value-only aggregate `phi { <4 x half>, i8 }` merging two conditional branches (as emitted
; by Apple's Metal compiler around conditional `air.sample_texture_2d_array.v4f16` calls in GMSShaders.metallib's
; `breadcrumbFragmentShader`). Hand-written, MIT.

source_filename = "struct_phi_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@__air_sampler_state = internal addrspace(2) constant i64 -9188470239253755319, align 8

define <4 x half> @struct_phi_fs(<2 x float> %uv, i32 %layer, ptr addrspace(1) %tex) local_unnamed_addr {
entry:
  %c = icmp sgt i32 %layer, 0
  br i1 %c, label %tbranch, label %fbranch

tbranch:
  %s0 = tail call { <4 x half>, i8 } @air.sample_texture_2d_array.v4f16(ptr addrspace(1) readonly captures(none) %tex, ptr addrspace(2) readonly captures(none) @__air_sampler_state, <2 x float> %uv, i32 %layer, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  br label %join

fbranch:
  %s1 = tail call { <4 x half>, i8 } @air.sample_texture_2d_array.v4f16(ptr addrspace(1) readonly captures(none) %tex, ptr addrspace(2) readonly captures(none) @__air_sampler_state, <2 x float> %uv, i32 0, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  br label %join

join:
  %m = phi { <4 x half>, i8 } [ %s0, %tbranch ], [ %s1, %fbranch ]
  %col = extractvalue { <4 x half>, i8 } %m, 0
  ret <4 x half> %col
}

declare { <4 x half>, i8 } @air.sample_texture_2d_array.v4f16(ptr addrspace(1) readonly captures(none), ptr addrspace(2) readonly captures(none), <2 x float>, i32, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.sampler_states = !{!9}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @struct_phi_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.fragment_input", !"user(locn1)", !"air.flat", !"air.arg_type_name", !"int", !"air.arg_name", !"layer"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<half, sample>", !"air.arg_name", !"tex"}
!9 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
