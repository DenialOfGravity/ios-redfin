; p010_decode (DSP-13, HM_YCBCR=native for format 543): two-plane 10-bit P010 ('x420'/'xf20') IOSurface
; unpacked straight from GPU memory into an RGBA16Unorm (110) texture with (R=Cr, G=Y, B=Cb, A=0xFFFF)
; raw MSB-aligned 10-bit code values (val & 0xFFC0) for HDRProcessing's hdr10_packed420_cif10 compute shader.
; Two pixels per thread: one uint32 luma word (Y0, Y1) + one uint32 chroma word (Cb, Cr) -> four uint32 stores.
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
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %gy, %h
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

  %lrow = mul i32 %gy, %lp
  %li0 = add i32 %lo, %lrow
  %li = add i32 %li0, %gx
  %lz = zext i32 %li to i64
  %lptr = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %lz
  %l = load i32, ptr addrspace(1) %lptr, align 4

  %cy = lshr i32 %gy, 1
  %crow = mul i32 %cy, %cp
  %ci0 = add i32 %co, %crow
  %ci = add i32 %ci0, %gx
  %cz = zext i32 %ci to i64
  %cptr = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %cz
  %c = load i32, ptr addrspace(1) %cptr, align 4

  %y0 = and i32 %l, 65472
  %y1s = lshr i32 %l, 16
  %y1 = and i32 %y1s, 65472
  %cb = and i32 %c, 65472
  %crs = lshr i32 %c, 16
  %cr = and i32 %crs, 65472

  %hi = or i32 %cb, -65536
  %y0h = shl i32 %y0, 16
  %lo0 = or i32 %cr, %y0h

  %orow = mul i32 %gy, %dp
  %x2 = shl i32 %x, 1
  %obase = add i32 %orow, %x2

  %o0z = zext i32 %obase to i64
  %o0p = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %o0z
  store i32 %lo0, ptr addrspace(1) %o0p, align 4

  %o1 = add i32 %obase, 1
  %o1z = zext i32 %o1 to i64
  %o1p = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %o1z
  store i32 %hi, ptr addrspace(1) %o1p, align 4

  %x1 = add i32 %x, 1
  %in1 = icmp ult i32 %x1, %w
  br i1 %in1, label %pix1, label %done

pix1:
  %y1h = shl i32 %y1, 16
  %lo1 = or i32 %cr, %y1h
  %o2 = add i32 %obase, 2
  %o2z = zext i32 %o2 to i64
  %o2p = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %o2z
  store i32 %lo1, ptr addrspace(1) %o2p, align 4

  %o3 = add i32 %obase, 3
  %o3z = zext i32 %o3 to i64
  %o3p = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %o3z
  store i32 %hi, ptr addrspace(1) %o3p, align 4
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
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
