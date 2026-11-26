; xr_encode (redfin ui90-xrenc, HM_XR_WB=gpu): pure-ALU branchless extended-range write-back (BGR10_XR / BGRA10_XR / RGB10A8_2P_XR10).
; Replaces the 768 KB DRAM LUT (5.2M random reads per 1125x1536 Safari tile, ~23.5 ms) with inline half->float + sRGB/XR10 ALU math.

source_filename = "xr_encode"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare float @air.fast_log2.f32(float)
declare float @air.fast_exp2.f32(float)

define void @xr_encode(ptr addrspace(2) %p, ptr addrspace(1) %src, ptr addrspace(1) %dst, ptr addrspace(1) %tab, ptr addrspace(1) %alpha, <2 x i32> %gid) local_unnamed_addr {
entry:
  %gx = extractelement <2 x i32> %gid, i32 0
  %gy = extractelement <2 x i32> %gid, i32 1
  %w = load i32, ptr addrspace(2) %p, align 4
  %ph = getelementptr inbounds i32, ptr addrspace(2) %p, i64 1
  %h = load i32, ptr addrspace(2) %ph, align 4
  %psp = getelementptr inbounds i32, ptr addrspace(2) %p, i64 2
  %sp = load i32, ptr addrspace(2) %psp, align 4
  %pdp = getelementptr inbounds i32, ptr addrspace(2) %p, i64 3
  %dp = load i32, ptr addrspace(2) %pdp, align 4
  %pwide = getelementptr inbounds i32, ptr addrspace(2) %p, i64 4
  %wide = load i32, ptr addrspace(2) %pwide, align 4
  %plut = getelementptr inbounds i32, ptr addrspace(2) %p, i64 5
  %lut = load i32, ptr addrspace(2) %plut, align 4
  %inx = icmp ult i32 %gx, %w
  %iny = icmp ult i32 %gy, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %srgb = icmp ne i32 %lut, 0
  %srow = mul i32 %gy, %sp
  %sx = shl i32 %gx, 1
  %si = add i32 %srow, %sx
  %sz = zext i32 %si to i64
  %spp = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %sz
  %lo = load i32, ptr addrspace(1) %spp, align 4
  %spp1 = getelementptr inbounds i32, ptr addrspace(1) %spp, i64 1
  %hi = load i32, ptr addrspace(1) %spp1, align 4
  %hr = and i32 %lo, 65535
  %hg = lshr i32 %lo, 16
  %hb = and i32 %hi, 65535
  %r_t16 = trunc i32 %hr to i16
  %r_hf = bitcast i16 %r_t16 to half
  %r_v0 = fpext half %r_hf to float
  %r_neg = fcmp olt float %r_v0, 0.0
  %r_nv = fneg float %r_v0
  %r_a = select i1 %r_neg, float %r_nv, float %r_v0
  %r_small = fcmp ole float %r_a, 0x3F69A5C380000000
  %r_lin = fmul float %r_a, 0x4029D70A40000000
  %r_safe = select i1 %r_small, float 1.0, float %r_a
  %r_lg = call float @air.fast_log2.f32(float %r_safe)
  %r_lgp = fmul float %r_lg, 0x3FDAAAAAA0000000
  %r_pw = call float @air.fast_exp2.f32(float %r_lgp)
  %r_sc = fmul float %r_pw, 0x3FF0E147A0000000
  %r_hi = fsub float %r_sc, 0x3FAC28F5C0000000
  %r_e = select i1 %r_small, float %r_lin, float %r_hi
  %r_ne = fneg float %r_e
  %r_vs = select i1 %r_neg, float %r_ne, float %r_e
  %r_v = select i1 %srgb, float %r_vs, float %r_v0
  %r_nn = fcmp oeq float %r_v, %r_v
  %r_vn = select i1 %r_nn, float %r_v, float 0.0
  %r_m = fmul float %r_vn, 0x407FE00000000000
  %r_c = fadd float %r_m, 0x4078080000000000
  %r_le0 = fcmp ole float %r_c, 0.0
  %r_c0 = select i1 %r_le0, float 0.0, float %r_c
  %r_ge = fcmp oge float %r_c0, 0x408FF80000000000
  %r_c1 = select i1 %r_ge, float 0x408FF80000000000, float %r_c0
  %r = fptoui float %r_c1 to i32
  %g_t16 = trunc i32 %hg to i16
  %g_hf = bitcast i16 %g_t16 to half
  %g_v0 = fpext half %g_hf to float
  %g_neg = fcmp olt float %g_v0, 0.0
  %g_nv = fneg float %g_v0
  %g_a = select i1 %g_neg, float %g_nv, float %g_v0
  %g_small = fcmp ole float %g_a, 0x3F69A5C380000000
  %g_lin = fmul float %g_a, 0x4029D70A40000000
  %g_safe = select i1 %g_small, float 1.0, float %g_a
  %g_lg = call float @air.fast_log2.f32(float %g_safe)
  %g_lgp = fmul float %g_lg, 0x3FDAAAAAA0000000
  %g_pw = call float @air.fast_exp2.f32(float %g_lgp)
  %g_sc = fmul float %g_pw, 0x3FF0E147A0000000
  %g_hi = fsub float %g_sc, 0x3FAC28F5C0000000
  %g_e = select i1 %g_small, float %g_lin, float %g_hi
  %g_ne = fneg float %g_e
  %g_vs = select i1 %g_neg, float %g_ne, float %g_e
  %g_v = select i1 %srgb, float %g_vs, float %g_v0
  %g_nn = fcmp oeq float %g_v, %g_v
  %g_vn = select i1 %g_nn, float %g_v, float 0.0
  %g_m = fmul float %g_vn, 0x407FE00000000000
  %g_c = fadd float %g_m, 0x4078080000000000
  %g_le0 = fcmp ole float %g_c, 0.0
  %g_c0 = select i1 %g_le0, float 0.0, float %g_c
  %g_ge = fcmp oge float %g_c0, 0x408FF80000000000
  %g_c1 = select i1 %g_ge, float 0x408FF80000000000, float %g_c0
  %g = fptoui float %g_c1 to i32
  %b_t16 = trunc i32 %hb to i16
  %b_hf = bitcast i16 %b_t16 to half
  %b_v0 = fpext half %b_hf to float
  %b_neg = fcmp olt float %b_v0, 0.0
  %b_nv = fneg float %b_v0
  %b_a = select i1 %b_neg, float %b_nv, float %b_v0
  %b_small = fcmp ole float %b_a, 0x3F69A5C380000000
  %b_lin = fmul float %b_a, 0x4029D70A40000000
  %b_safe = select i1 %b_small, float 1.0, float %b_a
  %b_lg = call float @air.fast_log2.f32(float %b_safe)
  %b_lgp = fmul float %b_lg, 0x3FDAAAAAA0000000
  %b_pw = call float @air.fast_exp2.f32(float %b_lgp)
  %b_sc = fmul float %b_pw, 0x3FF0E147A0000000
  %b_hi = fsub float %b_sc, 0x3FAC28F5C0000000
  %b_e = select i1 %b_small, float %b_lin, float %b_hi
  %b_ne = fneg float %b_e
  %b_vs = select i1 %b_neg, float %b_ne, float %b_e
  %b_v = select i1 %srgb, float %b_vs, float %b_v0
  %b_nn = fcmp oeq float %b_v, %b_v
  %b_vn = select i1 %b_nn, float %b_v, float 0.0
  %b_m = fmul float %b_vn, 0x407FE00000000000
  %b_c = fadd float %b_m, 0x4078080000000000
  %b_le0 = fcmp ole float %b_c, 0.0
  %b_c0 = select i1 %b_le0, float 0.0, float %b_c
  %b_ge = fcmp oge float %b_c0, 0x408FF80000000000
  %b_c1 = select i1 %b_ge, float 0x408FF80000000000, float %b_c0
  %b = fptoui float %b_c1 to i32
  %drow = mul i32 %gy, %dp
  %is_wide = icmp eq i32 %wide, 1
  br i1 %is_wide, label %wd, label %n

n:
  %g10 = shl i32 %g, 10
  %r20 = shl i32 %r, 20
  %bg = or i32 %b, %g10
  %v = or i32 %bg, %r20
  %ni = add i32 %drow, %gx
  %nz = zext i32 %ni to i64
  %np = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %nz
  store i32 %v, ptr addrspace(1) %np, align 4
  %is_two = icmp eq i32 %wide, 2
  br i1 %is_two, label %n2, label %done

n2:
  %ha2 = lshr i32 %hi, 16
  %a16 = trunc i32 %ha2 to i16
  %ahf = bitcast i16 %a16 to half
  %af0 = fpext half %ahf to float
  %anotnan = fcmp oeq float %af0, %af0
  %af = select i1 %anotnan, float %af0, float 0.0
  %am = fmul float %af, 0x406FE00000000000
  %ac = fadd float %am, 0x3FE0000000000000
  %ale0 = fcmp ole float %ac, 0.0
  %ac0 = select i1 %ale0, float 0.0, float %ac
  %age255 = fcmp oge float %ac0, 0x406FE00000000000
  %ac1 = select i1 %age255, float 0x406FE00000000000, float %ac0
  %au = fptoui float %ac1 to i32
  %ab = trunc i32 %au to i8
  %pao = getelementptr inbounds i32, ptr addrspace(2) %p, i64 6
  %aoff = load i32, ptr addrspace(2) %pao, align 4
  %pap = getelementptr inbounds i32, ptr addrspace(2) %p, i64 7
  %apitch = load i32, ptr addrspace(2) %pap, align 4
  %ay = mul i32 %gy, %apitch
  %a0 = add i32 %aoff, %ay
  %ai8 = add i32 %a0, %gx
  %az8 = zext i32 %ai8 to i64
  %ap8 = getelementptr inbounds i8, ptr addrspace(1) %alpha, i64 %az8
  store i8 %ab, ptr addrspace(1) %ap8, align 1
  br label %done

wd:
  %ha = lshr i32 %hi, 16
  %a_t16 = trunc i32 %ha to i16
  %a_hf = bitcast i16 %a_t16 to half
  %a_v0 = fpext half %a_hf to float
  %a_v = fadd float %a_v0, 0.0
  %a_nn = fcmp oeq float %a_v, %a_v
  %a_vn = select i1 %a_nn, float %a_v, float 0.0
  %a_m = fmul float %a_vn, 0x407FE00000000000
  %a_c = fadd float %a_m, 0x4078080000000000
  %a_le0 = fcmp ole float %a_c, 0.0
  %a_c0 = select i1 %a_le0, float 0.0, float %a_c
  %a_ge = fcmp oge float %a_c0, 0x408FF80000000000
  %a_c1 = select i1 %a_ge, float 0x408FF80000000000, float %a_c0
  %a = fptoui float %a_c1 to i32
  %b6 = shl i32 %b, 6
  %g22 = shl i32 %g, 22
  %w0 = or i32 %b6, %g22
  %r6 = shl i32 %r, 6
  %a22 = shl i32 %a, 22
  %w1 = or i32 %r6, %a22
  %dx = shl i32 %gx, 1
  %di = add i32 %drow, %dx
  %dz = zext i32 %di to i64
  %dpp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %dz
  store i32 %w0, ptr addrspace(1) %dpp, align 4
  %dpp1 = getelementptr inbounds i32, ptr addrspace(1) %dpp, i64 1
  store i32 %w1, ptr addrspace(1) %dpp1, align 4
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @xr_encode, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9, !10}
!5 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 32, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"P", !"air.arg_name", !"p"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"tab"}
!9 = !{i32 4, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"alpha"}
!10 = !{i32 5, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
