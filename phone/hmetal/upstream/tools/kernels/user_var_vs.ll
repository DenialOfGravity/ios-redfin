; user_var_vs (GPU-21): SPIRV-Cross / Filament-shaped vertex shader writing 4 explicit [[user(locnN)]] varyings
; (locn0, locn4, locn5, locn10 flat int), where the paired fragment shader omits locn0 and locn5 and reads only
; locn4 and flat int locn10. Without by-name [[user(...)]] linkage, FS VAR0 (locn4) received VS VAR0 (locn0) and
; FS VAR1 (locn10, flat int instance index) received VS VAR1 (locn4 float bits). Hand-written, MIT.

source_filename = "user_var_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <4 x float>, <2 x float>, i32, <4 x float> }> @user_var_vs(i32 %vid) local_unnamed_addr {
  %c1 = icmp eq i32 %vid, 1
  %c0 = icmp eq i32 %vid, 0
  %p1 = select i1 %c1, <4 x float> <float 3.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float -1.000000e+00, float -3.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %pos = select i1 %c0, <4 x float> <float -1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p1
  %r0 = insertvalue <{ <4 x float>, <4 x float>, <2 x float>, i32, <4 x float> }> undef, <4 x float> <float 9.000000e+00, float 8.000000e+00, float 7.000000e+00, float 6.000000e+00>, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float>, <2 x float>, i32, <4 x float> }> %r0, <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>, 1
  %r2 = insertvalue <{ <4 x float>, <4 x float>, <2 x float>, i32, <4 x float> }> %r1, <2 x float> <float 1.250000e-01, float 8.750000e-01>, 2
  %r3 = insertvalue <{ <4 x float>, <4 x float>, <2 x float>, i32, <4 x float> }> %r2, i32 7, 3
  %r4 = insertvalue <{ <4 x float>, <4 x float>, <2 x float>, i32, <4 x float> }> %r3, <4 x float> %pos, 4
  ret <{ <4 x float>, <4 x float>, <2 x float>, i32, <4 x float> }> %r4
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @user_var_vs, !3, !9}
!3 = !{!4, !5, !6, !7, !8}
!4 = !{!"air.vertex_output", !"user(locn0)", !"air.arg_type_name", !"float4", !"air.arg_name", !"variable_renderedDepth"}
!5 = !{!"air.vertex_output", !"user(locn4)", !"air.arg_type_name", !"float4", !"air.arg_name", !"vertex_color"}
!6 = !{!"air.vertex_output", !"user(locn5)", !"air.arg_type_name", !"float2", !"air.arg_name", !"vertex_uv01"}
!7 = !{!"air.vertex_output", !"user(locn10)", !"air.arg_type_name", !"int", !"air.arg_name", !"instance_index"}
!8 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"gl_Position"}
!9 = !{!10}
!10 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
