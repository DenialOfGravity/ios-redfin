; user_var_fs (GPU-21): SPIRV-Cross / Filament-shaped fragment shader reading only [[user(locn4)]] (vertex_color) and
; flat [[user(locn10)]] (int instance_index == 7), omitting [[user(locn0)]] and [[user(locn5)]] from its signature.
; Returns vertex_color when instance_index == 7, else (1, 0, 0, 1) so an end-to-end FakeGpu draw verifies the exact
; registers arrived across the VPC. Hand-written, MIT.

source_filename = "user_var_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @user_var_fs(<4 x float> %col, i32 %inst) local_unnamed_addr {
  %ok = icmp eq i32 %inst, 7
  %out = select i1 %ok, <4 x float> %col, <4 x float> <float 1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>
  ret <4 x float> %out
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @user_var_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.fragment_input", !"user(locn4)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"vertex_color"}
!7 = !{i32 1, !"air.fragment_input", !"user(locn10)", !"air.flat", !"air.arg_type_name", !"int", !"air.arg_name", !"instance_index"}
