; tri_lut_fs (DSP-14): fragment stage reading two 16-bit half tables from a read-only 131072-byte device [[buffer(7)]]
; alongside [[texture(0)]], exercising lowerLutBuffers -> 256x256 FMT6_16_UINT TP txf/isam lowering.
; Hand-written, MIT.

source_filename = "tri_lut_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%struct.LutPair = type { [32768 x half], [32768 x half] }

@__air_sampler_state = internal addrspace(2) constant i64 34901797600493641, align 8

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @tri_lut_fs(<4 x float> %c, ptr addrspace(1) %tex, ptr addrspace(1) readonly %lut) local_unnamed_addr {
  %uv = shufflevector <4 x float> %c, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %s = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) @__air_sampler_state, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %sv = extractvalue { <4 x float>, i8 } %s, 0
  %r = extractelement <4 x float> %sv, i32 0
  %g = extractelement <4 x float> %sv, i32 1
  %rs = fmul float %r, 3.276700e+04
  %gs = fmul float %g, 3.276700e+04
  %ri = fptoui float %rs to i32
  %gi = fptoui float %gs to i32
  %rm = and i32 %ri, 32767
  %gm = and i32 %gi, 32767
  %p0 = getelementptr inbounds %struct.LutPair, ptr addrspace(1) %lut, i64 0, i32 0, i32 %rm
  %p1 = getelementptr inbounds %struct.LutPair, ptr addrspace(1) %lut, i64 0, i32 1, i32 %gm
  %h0 = load half, ptr addrspace(1) %p0, align 2
  %h1 = load half, ptr addrspace(1) %p1, align 2
  %f0 = fpext half %h0 to float
  %f1 = fpext half %h1 to float
  %o0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %f0, i32 0
  %o1 = insertelement <4 x float> %o0, float %f1, i32 1
  ret <4 x float> %o1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!air.sampler_states = !{!10}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_lut_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.fragment_input", !"generated(5colorDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"tex"}
!8 = !{i32 2, !"air.buffer", !"air.location_index", i32 7, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 131072, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"GammaLUTs", !"air.arg_name", !"lut"}
!10 = !{!"air.sampler_state", ptr addrspace(2) @__air_sampler_state}
