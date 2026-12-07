; xr_rb_fs (DSP-14): RB-accelerated extended-range ('w30r' / '&w4a' / 'b3a8') -> RGBA16Float decode fragment shader.
; Reads packed XR words (and optional 'b3a8' plane-1 A8 bytes) plus Texture::xrGpuTable (1024x4 R32Uint) through
; the TP L1 cache (txf / isam) and writes exact half4 directly through the RB CCU at THREAD128, eliminating the
; ~13.7 ms/frame Adreno 620 stib SSBO store bottleneck of compute xr_decode.
; Hand-written, MIT.

source_filename = "xr_rb_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32)

define <4 x half> @xr_rb_fs(<4 x float> %pos, ptr addrspace(2) readonly %p, ptr addrspace(1) %src, ptr addrspace(1) %tab, ptr addrspace(1) %alpha) local_unnamed_addr {
entry:
  %fx = extractelement <4 x float> %pos, i32 0
  %fy = extractelement <4 x float> %pos, i32 1
  %px = fptoui float %fx to i32
  %py = fptoui float %fy to i32
  %c0 = insertelement <2 x i32> poison, i32 %px, i32 0
  %coord = insertelement <2 x i32> %c0, i32 %py, i32 1

  %wide = load i32, ptr addrspace(2) %p, align 4
  %plut = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %lutRow = load i32, ptr addrspace(2) %plut, align 4

  %sr = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %src, <2 x i32> %coord, i32 0, i32 0)
  %sv = extractvalue { <4 x i32>, i8 } %sr, 0
  %w0 = extractelement <4 x i32> %sv, i32 0

  %is_wide = icmp eq i32 %wide, 1
  br i1 %is_wide, label %wd, label %n

n:
  %nr0 = lshr i32 %w0, 20
  %nr = and i32 %nr0, 1023
  %ng0 = lshr i32 %w0, 10
  %ng = and i32 %ng0, 1023
  %nb = and i32 %w0, 1023
  %is_two = icmp eq i32 %wide, 2
  br i1 %is_two, label %n2, label %out

n2:
  %ar = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %alpha, <2 x i32> %coord, i32 0, i32 0)
  %av = extractvalue { <4 x i32>, i8 } %ar, 0
  %ab = extractelement <4 x i32> %av, i32 0
  %au = and i32 %ab, 255
  %ac0 = insertelement <2 x i32> <i32 0, i32 3>, i32 %au, i32 0
  %atr = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %tab, <2 x i32> %ac0, i32 0, i32 0)
  %atv = extractvalue { <4 x i32>, i8 } %atr, 0
  %a2 = extractelement <4 x i32> %atv, i32 0
  br label %out

wd:
  %w1 = extractelement <4 x i32> %sv, i32 1
  %wb0 = lshr i32 %w0, 6
  %wb = and i32 %wb0, 1023
  %wg = lshr i32 %w0, 22
  %wr0 = lshr i32 %w1, 6
  %wr = and i32 %wr0, 1023
  %wa0 = lshr i32 %w1, 22
  %wc0 = insertelement <2 x i32> <i32 0, i32 2>, i32 %wa0, i32 0
  %wtr = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %tab, <2 x i32> %wc0, i32 0, i32 0)
  %wtv = extractvalue { <4 x i32>, i8 } %wtr, 0
  %wa = extractelement <4 x i32> %wtv, i32 0
  br label %out

out:
  %r = phi i32 [ %nr, %n ], [ %nr, %n2 ], [ %wr, %wd ]
  %g = phi i32 [ %ng, %n ], [ %ng, %n2 ], [ %wg, %wd ]
  %b = phi i32 [ %nb, %n ], [ %nb, %n2 ], [ %wb, %wd ]
  %a = phi i32 [ 15360, %n ], [ %a2, %n2 ], [ %wa, %wd ]

  %rc0 = insertelement <2 x i32> poison, i32 %r, i32 0
  %rc = insertelement <2 x i32> %rc0, i32 %lutRow, i32 1
  %gc0 = insertelement <2 x i32> poison, i32 %g, i32 0
  %gc = insertelement <2 x i32> %gc0, i32 %lutRow, i32 1
  %bc0 = insertelement <2 x i32> poison, i32 %b, i32 0
  %bc = insertelement <2 x i32> %bc0, i32 %lutRow, i32 1

  %rtr = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %tab, <2 x i32> %rc, i32 0, i32 0)
  %gtr = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %tab, <2 x i32> %gc, i32 0, i32 0)
  %btr = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %tab, <2 x i32> %bc, i32 0, i32 0)
  %rtv = extractvalue { <4 x i32>, i8 } %rtr, 0
  %gtv = extractvalue { <4 x i32>, i8 } %gtr, 0
  %btv = extractvalue { <4 x i32>, i8 } %btr, 0
  %hr32 = extractelement <4 x i32> %rtv, i32 0
  %hg32 = extractelement <4 x i32> %gtv, i32 0
  %hb32 = extractelement <4 x i32> %btv, i32 0

  %hr16 = trunc i32 %hr32 to i16
  %hg16 = trunc i32 %hg32 to i16
  %hb16 = trunc i32 %hb32 to i16
  %ha16 = trunc i32 %a to i16
  %hr = bitcast i16 %hr16 to half
  %hg = bitcast i16 %hg16 to half
  %hb = bitcast i16 %hb16 to half
  %ha = bitcast i16 %ha16 to half

  %o0 = insertelement <4 x half> poison, half %hr, i32 0
  %o1 = insertelement <4 x half> %o0, half %hg, i32 1
  %o2 = insertelement <4 x half> %o1, half %hb, i32 2
  %o3 = insertelement <4 x half> %o2, half %ha, i32 3
  ret <4 x half> %o3
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @xr_rb_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!5 = !{!6, !7, !8, !9, !10}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"XrRbP", !"air.arg_name", !"p"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"src"}
!9 = !{i32 3, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"tab"}
!10 = !{i32 4, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"alpha"}
