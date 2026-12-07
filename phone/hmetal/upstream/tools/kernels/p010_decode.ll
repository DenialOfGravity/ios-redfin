; p010_decode (DSP-13/DSP-14, HM_YCBCR=native for format 543): two-plane 10-bit P010 ('x420'/'xf20') IOSurface
; unpacked straight from GPU memory into an RGBA16Unorm (110) texture with (R=Cr, G=Y, B=Cb, A=0xFFFF)
; raw MSB-aligned 10-bit code values (val & 0xFFC0) for HDRProcessing's hdr10_packed420_cif10 compute shader.
; (DSP-14) 2x2 pixel quad per thread (dispatched with 64x1 workgroups): one uint32 chroma load shared across both rows,
; two uint32 luma loads, and two 128-bit coalesced <4 x i32> vector stores (with <2 x i32> edge fallback for odd widths).
;
;     struct P { uint w, h, lumaOff, lumaPitch, chromaOff, chromaPitch, dstPitch; };
;     kernel void p010_decode(constant P& p [[buffer(0)]], device const uint* src [[buffer(1)]], device uint* dst [[buffer(2)]],
;                             uint2 gid [[thread_position_in_grid]])

source_filename = "p010_decode"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @p010_decode(ptr addrspace(2) %p, ptr addrspace(1) %src, ptr addrspace(1) %dst, <2 x i32> %gid) local_unnamed_addr {
entry:
  %gx = extractelement <2 x i32> %gid, i32 0
  %gy = extractelement <2 x i32> %gid, i32 1
  %w = load i32, ptr addrspace(2) %p, align 4
  %ph = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %h = load i32, ptr addrspace(2) %ph, align 4
  %x = shl i32 %gx, 1
  %y0 = shl i32 %gy, 1
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y0, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %plo = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %lo = load i32, ptr addrspace(2) %plo, align 4
  %plp = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %lp = load i32, ptr addrspace(2) %plp, align 4
  %pco = getelementptr inbounds i32, ptr addrspace(2) %p, i64 4
  %co = load i32, ptr addrspace(2) %pco, align 4
  %pcp = getelementptr inbounds i32, ptr addrspace(2) %p, i64 5
  %cp = load i32, ptr addrspace(2) %pcp, align 4
  %pdp = getelementptr inbounds i32, ptr addrspace(2) %p, i64 6
  %dp = load i32, ptr addrspace(2) %pdp, align 4

  ; Shared chroma load for both rows y0 and y0+1 (4:2:0)
  %crow = mul i32 %gy, %cp
  %ci0 = add i32 %co, %crow
  %ci = add i32 %ci0, %gx
  %cz = zext i32 %ci to i64
  %cptr = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %cz
  %c = load i32, ptr addrspace(1) %cptr, align 4

  %cb = and i32 %c, 65472
  %crs = lshr i32 %c, 16
  %cr = and i32 %crs, 65472
  %hi = or i32 %cb, -65536

  ; Row 0 luma load
  %lrow0 = mul i32 %y0, %lp
  %li00 = add i32 %lo, %lrow0
  %li0 = add i32 %li00, %gx
  %lz0 = zext i32 %li0 to i64
  %lptr0 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %lz0
  %l0 = load i32, ptr addrspace(1) %lptr0, align 4

  %y00 = and i32 %l0, 65472
  %y01s = lshr i32 %l0, 16
  %y01 = and i32 %y01s, 65472
  %y00h = shl i32 %y00, 16
  %lo00 = or i32 %cr, %y00h

  %orow0 = mul i32 %y0, %dp
  %x2 = shl i32 %x, 1
  %obase0 = add i32 %orow0, %x2
  %o0z = zext i32 %obase0 to i64
  %o0p = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %o0z

  %x1 = add i32 %x, 1
  %full2 = icmp ult i32 %x1, %w
  br i1 %full2, label %row0_vec4, label %row0_vec2

row0_vec4:
  %y01h = shl i32 %y01, 16
  %lo01 = or i32 %cr, %y01h
  %v0a = insertelement <4 x i32> undef, i32 %lo00, i32 0
  %v0b = insertelement <4 x i32> %v0a, i32 %hi, i32 1
  %v0c = insertelement <4 x i32> %v0b, i32 %lo01, i32 2
  %v0d = insertelement <4 x i32> %v0c, i32 %hi, i32 3
  store <4 x i32> %v0d, ptr addrspace(1) %o0p, align 16
  br label %check_row1

row0_vec2:
  %e0a = insertelement <2 x i32> undef, i32 %lo00, i32 0
  %e0b = insertelement <2 x i32> %e0a, i32 %hi, i32 1
  store <2 x i32> %e0b, ptr addrspace(1) %o0p, align 8
  br label %check_row1

check_row1:
  %y1 = add i32 %y0, 1
  %iny1 = icmp ult i32 %y1, %h
  br i1 %iny1, label %row1, label %done

row1:
  %li1 = add i32 %li0, %lp
  %lz1 = zext i32 %li1 to i64
  %lptr1 = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %lz1
  %l1 = load i32, ptr addrspace(1) %lptr1, align 4

  %y10 = and i32 %l1, 65472
  %y11s = lshr i32 %l1, 16
  %y11 = and i32 %y11s, 65472
  %y10h = shl i32 %y10, 16
  %lo10 = or i32 %cr, %y10h

  %obase1 = add i32 %obase0, %dp
  %o1z = zext i32 %obase1 to i64
  %o1p = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %o1z
  br i1 %full2, label %row1_vec4, label %row1_vec2

row1_vec4:
  %y11h = shl i32 %y11, 16
  %lo11 = or i32 %cr, %y11h
  %v1a = insertelement <4 x i32> undef, i32 %lo10, i32 0
  %v1b = insertelement <4 x i32> %v1a, i32 %hi, i32 1
  %v1c = insertelement <4 x i32> %v1b, i32 %lo11, i32 2
  %v1d = insertelement <4 x i32> %v1c, i32 %hi, i32 3
  store <4 x i32> %v1d, ptr addrspace(1) %o1p, align 16
  br label %done

row1_vec2:
  %e1a = insertelement <2 x i32> undef, i32 %lo10, i32 0
  %e1b = insertelement <2 x i32> %e1a, i32 %hi, i32 1
  store <2 x i32> %e1b, ptr addrspace(1) %o1p, align 8
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @p010_decode, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 28, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 28, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"P", !"air.arg_name", !"p"}
!6 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!7 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
