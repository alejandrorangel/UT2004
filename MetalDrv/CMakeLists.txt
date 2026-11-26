# The Objective-C++ backend builds apart from ut_common, the engine's flags (-fshort-wchar, packing) break the Apple frameworks.
enable_language(OBJCXX)
add_library(MetalBackend STATIC Src/MetalBackend.mm Src/MetalShader.cpp)
target_compile_options(MetalBackend PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
set_target_properties(MetalBackend PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_STANDARD 17)
# Translates the GLSL the materials compile to, see MetalShader.h.
find_package(glslang CONFIG REQUIRED)
foreach(p spirv_cross_core spirv_cross_glsl spirv_cross_msl)
  find_package(${p} CONFIG REQUIRED)
endforeach()
target_link_libraries(MetalBackend PRIVATE glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits spirv-cross-msl)
target_link_libraries(MetalBackend PUBLIC SDL3::SDL3 "-framework Metal" "-framework MetalFX" "-framework QuartzCore" "-framework Foundation")

ut_module(MetalDrv SHARED
  SOURCES MetalDrv.cpp MetalMaterial.cpp MetalRenderDevice.cpp MetalRenderInterface.cpp MetalResource.cpp
  DEPS Engine)
target_link_libraries(MetalDrv PRIVATE GLSLMaterial MetalBackend SDL3::SDL3 ${SQUISH_TARGET})
