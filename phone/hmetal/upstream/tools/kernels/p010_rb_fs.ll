; p010_rb_fs (DSP-14): RB-accelerated 10-bit P010 -> RGBA16Unorm unpack fragment shader.
; Samples plane 0 R16Unorm (Y) and plane 1 RG16Unorm (Cb, Cr) through TP L1 cache (with direct-varying prefetch),
; masks low 6 bits (& 0xFFC0) bit-exact across all 65536 uint16 values, and writes (Cr, Y, Cb, 1.0) via RB CCU.

source_filename = "p010_rb_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@__air_sampler_state = internal addrspace(2) constant i64 34901797600493641, align 8

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @p010_rb_fs(<4 x float> %uv4, ptr addrspace(1) %ytex, ptr addrspace(1) %uvtex) local_unnamed_addr {
  %uv = shufflevector <4 x float> %uv4, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %ys = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %ytex, ptr addrspace(2) @__air_sampler_state, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %cs = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %uvtex, ptr addrspace(2) @__air_sampler_state, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %yv = extractvalue { <4 x float>, i8 } %ys, 0
  %cv = extractvalue { <4 x float>, i8 } %cs, 0
  %yf = extractelement <4 x float> %yv, i32 0
  %cbf = extractelement <4 x float> %cv, i32 0
  %crf = extractelement <4 x float> %cv, i32 1

  ; Mask low 6 bits (& 0xFFC0) bit-exact: u = (uint)(f * 65535.0 + 0.5) & 65472; out = (float)u * (1/65535.0)
  %y_s = fmul float %yf, 6.553500e+04
  %y_r = fadd float %y_s, 5.000000e-01
  %y_u = fptoui float %y_r to i32
  %y_m = and i32 %y_u, 65472
  %y_f = uitofp i32 %y_m to float
  %y_o = fmul float %y_f, 0x3EF0001000000000

  %cb_s = fmul float %cbf, 6.553500e+04
  %cb_r = fadd float %cb_s, 5.000000e-01
  %cb_u = fptoui float %cb_r to i32
  %cb_m = and i32 %cb_u, 65472
  %cb_f = uitofp i32 %cb_m to float
  %cb_o = fmul float %cb_f, 0x3EF0001000000000

  %cr_s = fmul float %crf, 6.553500e+04
  %cr_r = fadd float %cr_s, 5.000000e-01
  %cr_u = fptoui float %cr_r to i32
  %cr_m = and i32 %cr_u, 65472
  %cr_f = uitofp i32 %cr_m to float
  %cr_o = fmul float %cr_f, 0x3EF0001000000000

  %o0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %cr_o, i32 0
  %o1 = insertelement <4 x float> %o0, float %y_o, i32 1
  %o2 = insertelement <4 x float> %o1, float %cb_o, i32 2
  ret <4 x float> %o2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.sampler_states = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @p010_rb_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.fragment_input", !"generated(2uvDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"uv4"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"ytex"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"uvtex"}
!10 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
