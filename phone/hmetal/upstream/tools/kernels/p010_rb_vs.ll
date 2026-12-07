; p010_rb_vs (DSP-14): 3-vertex fullscreen triangle for RB-accelerated P010 -> RGBA16Unorm unpack.
; Metal NDC: y=+1 is top (v=0), y=-1 is bottom (v=1), x=-1 is left (u=0), x=+1 is right (u=1).
;   vid 0: pos=(-1,  1, 0, 1), uv=(0, 0)
;   vid 1: pos=( 3,  1, 0, 1), uv=(2, 0)
;   vid 2: pos=(-1, -3, 0, 1), uv=(0, 2)

source_filename = "p010_rb_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <4 x float> }> @p010_rb_vs(i32 %vid) local_unnamed_addr {
  %c1 = icmp eq i32 %vid, 1
  %c0 = icmp eq i32 %vid, 0
  %p1 = select i1 %c1, <4 x float> <float 3.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float -1.000000e+00, float -3.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %p0 = select i1 %c0, <4 x float> <float -1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p1
  %u1 = select i1 %c1, <4 x float> <float 2.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float 0.000000e+00, float 2.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %u0 = select i1 %c0, <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %u1
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %p0, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %u0, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @p010_rb_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4"}
!5 = !{!"air.vertex_output", !"generated(2uvDv4_f)", !"air.arg_type_name", !"float4"}
!6 = !{!7}
!7 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
