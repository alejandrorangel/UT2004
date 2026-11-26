# The Objective-C++ backend builds apart from ut_common, the engine's flags (-fshort-wchar, packing) break the Apple frameworks.
enable_language(OBJCXX)
add_library(MetalBackend STATIC Src/MetalBackend.mm)
target_compile_options(MetalBackend PRIVATE -fobjc-arc)
set_target_properties(MetalBackend PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MetalBackend PUBLIC SDL3::SDL3 "-framework Metal" "-framework QuartzCore" "-framework Foundation")

ut_module(MetalDrv SHARED
  SOURCES MetalDrv.cpp MetalRenderDevice.cpp MetalRenderInterface.cpp
  DEPS Engine)
target_link_libraries(MetalDrv PRIVATE MetalBackend SDL3::SDL3)
