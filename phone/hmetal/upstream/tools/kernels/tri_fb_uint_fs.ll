; tri_fb_uint_fs (GPU-14): a fragment function that reads an integer colour target
; via framebuffer fetch alongside a float colour target (Rive Metal PLS shape):
;
;     struct Out { float4 color [[color(0)]]; uint tag [[color(1)]]; };
;     fragment Out tri_fb_uint_fs(float4 c [[color(0)]], uint tag [[color(1)]])
;     {
;       return { c, tag + 1u };
;     }
;
; Hand-written, ours, MIT.

source_filename = "tri_fb_uint_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%struct.Out = type { <4 x float>, i32 }

define %struct.Out @tri_fb_uint_fs(<4 x float> %c, i32 %tag) local_unnamed_addr {
  %next = add i32 %tag, 1
  %r0 = insertvalue %struct.Out poison, <4 x float> %c, 0
  %r1 = insertvalue %struct.Out %r0, i32 %next, 1
  ret %struct.Out %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_fb_uint_fs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"uint"}
!6 = !{!7, !8}
!7 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!8 = !{i32 1, !"air.render_target", i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"tag"}
