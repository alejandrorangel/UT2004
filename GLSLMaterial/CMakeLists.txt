# The material compiler OpenGLDrv and MetalDrv share, linked into each.
add_library(GLSLMaterial STATIC Src/GLSLMaterial.cpp Src/GLSLPostProcess.cpp Src/GLSLView.cpp Src/GLSLFog.cpp)
target_include_directories(GLSLMaterial PUBLIC Inc)
target_link_libraries(GLSLMaterial PUBLIC Engine PRIVATE ut_common)
# Part of shared libraries, and each keeps its own copy instead of binding to the first loaded.
set_target_properties(GLSLMaterial PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
