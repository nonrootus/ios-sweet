; rodin: framebuffer-fetches colour 0 and writes it back with red and blue swapped.
source_filename = "fbs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <{ <4 x float> }> @fbs(<4 x float> %0) local_unnamed_addr {
  %s = shufflevector <4 x float> %0, <4 x float> undef, <4 x i32> <i32 2, i32 1, i32 0, i32 3>
  %2 = insertvalue <{ <4 x float> }> undef, <4 x float> %s, 0
  ret <{ <4 x float> }> %2
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.compile_options = !{!2}
!air.fragment = !{!3}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 2, i32 0}
!2 = !{!"air.compile.framebuffer_fetch_enable"}
!3 = !{ptr @fbs, !4, !6}
!4 = !{!5}
!5 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{!7}
!7 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
