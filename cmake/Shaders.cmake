# Compiles GLSL to SPIR-V with glslc (shaderc) or glslangValidator.

set(_hailstone_glslc_hints)
if(ANDROID AND DEFINED ANDROID_NDK)
  list(APPEND _hailstone_glslc_hints
    "${ANDROID_NDK}/shader-tools/windows-x86_64"
    "${ANDROID_NDK}/shader-tools/linux-x86_64"
    "${ANDROID_NDK}/shader-tools/darwin-x86_64")
endif()
find_program(HAILSTONE_GLSLC glslc HINTS ${_hailstone_glslc_hints})
find_program(HAILSTONE_GLSLANG NAMES glslangValidator glslang)
if(NOT HAILSTONE_GLSLC AND NOT HAILSTONE_GLSLANG)
  message(FATAL_ERROR "Need glslc (shaderc) or glslangValidator to compile shaders")
endif()

set(HAILSTONE_SHADER_OUT ${PROJECT_BINARY_DIR}/shaders)
# The run folder's copy (build/hailstone/shaders, where the executable looks): each shader is copied there when it
# is compiled, so a change to a shader alone reaches it without the executable being relinked.
set(HAILSTONE_SHADER_RUN ${PROJECT_BINARY_DIR}/hailstone/shaders)
# Files the shaders #include (GL_GOOGLE_include_directive): a change rebuilds every shader.
set(HAILSTONE_SHADER_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/shaders/lighting.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/classic_light.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/zone_surface.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/ao_kernel.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/shadow_filter.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/ao_blur.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/motion.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/reactive.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/coverage.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/sample_coverage.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/weather.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/puddle_cover.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/shaders/preview_alpha.glsl
                          ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr1/ffx_a.h
                          ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr1/ffx_fsr1.h)
# AMD's FSR 1 headers (fsr_easu.frag, fsr_rcas.frag).
set(HAILSTONE_SHADER_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr1)

function(hailstone_add_shaders target)
  set(outputs)
  foreach(src ${ARGN})
    get_filename_component(name ${src} NAME)
    get_filename_component(ext ${src} EXT)
    set(out ${HAILSTONE_SHADER_OUT}/${name}.spv)
    # Compute shaders target Vulkan 1.2 (SPIR-V 1.5) so compilers emit OpExecutionMode LocalSize rather than
    # SPIR-V 1.6 OpExecutionModeId LocalSizeId (which requires VK_KHR_maintenance4 and triggers a Qualcomm Adreno
    # driver bug where compute dispatches such as clouds.comp silently produce zeroes).
    if(ext STREQUAL ".comp")
      set(target_env vulkan1.2)
    else()
      set(target_env vulkan1.3)
    endif()
    if(HAILSTONE_GLSLC)
      set(cmd ${HAILSTONE_GLSLC} --target-env=${target_env} -O -I ${HAILSTONE_SHADER_INCLUDE_DIR} -o ${out} ${CMAKE_CURRENT_SOURCE_DIR}/${src})
    else()
      set(cmd ${HAILSTONE_GLSLANG} -V --target-env ${target_env} -I${HAILSTONE_SHADER_INCLUDE_DIR} -o ${out} ${CMAKE_CURRENT_SOURCE_DIR}/${src})
    endif()
    add_custom_command(OUTPUT ${out}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${HAILSTONE_SHADER_OUT}
      COMMAND ${cmd}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${HAILSTONE_SHADER_RUN}
      COMMAND ${CMAKE_COMMAND} -E copy ${out} ${HAILSTONE_SHADER_RUN}/${name}.spv
      DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${src} ${HAILSTONE_SHADER_INCLUDES}
      COMMENT "Compiling shader ${name}"
      VERBATIM)
    list(APPEND outputs ${out})
  endforeach()
  add_custom_target(${target} DEPENDS ${outputs})
endfunction()

# A shared shader body compiled with a different policy. Preview fragments may write SampleMask; the world
# variant must not declare it while fixed-function alpha-to-coverage is enabled on affected drivers.
function(hailstone_add_shader_variant target name src)
  get_filename_component(ext ${src} EXT)
  set(out ${HAILSTONE_SHADER_OUT}/${name}.spv)
  if(ext STREQUAL ".comp")
    set(target_env vulkan1.2)
  else()
    set(target_env vulkan1.3)
  endif()
  if(HAILSTONE_GLSLC)
    set(cmd ${HAILSTONE_GLSLC} --target-env=${target_env} -O -I ${HAILSTONE_SHADER_INCLUDE_DIR} ${ARGN} -o ${out} ${CMAKE_CURRENT_SOURCE_DIR}/${src})
  else()
    set(cmd ${HAILSTONE_GLSLANG} -V --target-env ${target_env} -I${HAILSTONE_SHADER_INCLUDE_DIR} ${ARGN} -o ${out} ${CMAKE_CURRENT_SOURCE_DIR}/${src})
  endif()
  add_custom_command(OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${HAILSTONE_SHADER_OUT} ${HAILSTONE_SHADER_RUN}
    COMMAND ${cmd}
    COMMAND ${CMAKE_COMMAND} -E copy ${out} ${HAILSTONE_SHADER_RUN}/${name}.spv
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${src} ${HAILSTONE_SHADER_INCLUDES}
    COMMENT "Compiling shader variant ${name}"
    VERBATIM)
  add_custom_target(${target} DEPENDS ${outputs})
endfunction()

# AMD FSR 3.1's upscaler passes (third_party/fidelityfx, compute): each pass compiled once in the permutation
# Hailstone uses (render/fsr3_upscaler.cpp): HDR colour, reverse depth, motion vectors at the render size and
# without jitter, 32-bit maths; the accumulate pass twice, with and without sharpening. The history is reprojected
# with the Lanczos table (REPROJECT_USE_LANCZOS_TYPE=1, the r_lanczos_lut image), the permutation AMD's runtime picks
# on its own GPUs (ffx_fsr3upscaler.cpp useLut; the reference elsewhere): the reference's sin() per tap made the
# accumulate pass take 3.7 ms of a 6.4 ms frame on an Intel Iris Xe (1280x720 from 67 %), the table 2.0 ms.
# Output as build/hailstone/shaders/fsr3_<pass>.spv.
set(HAILSTONE_FSR3_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx)
file(GLOB HAILSTONE_FSR3_HEADERS ${HAILSTONE_FSR3_DIR}/gpu/*.h ${HAILSTONE_FSR3_DIR}/gpu/*/*.h)
function(hailstone_add_fsr3_shaders target)
  set(defines -DFFX_GPU=1 -DFFX_GLSL=1 -DFFX_HALF=0
              -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
              -DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
              -DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=0
              -DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
              -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
              -DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=1
              -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=1
              -DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1
              -DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0
              -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=1)
  set(outputs)
  # pass name, then the sharpening option
  set(passes prepare_inputs:0 luma_pyramid:0 shading_change_pyramid:0 shading_change:0 prepare_reactivity:0
             luma_instability:0 accumulate:0 accumulate:1 rcas:0)
  foreach(entry ${passes})
    string(REPLACE ":" ";" parts ${entry})
    list(GET parts 0 pass)
    list(GET parts 1 sharpen)
    set(name fsr3_${pass})
    if(sharpen)
      set(name fsr3_${pass}_sharpen)
    endif()
    set(src ${HAILSTONE_FSR3_DIR}/shaders/ffx_fsr3upscaler_${pass}_pass.glsl)
    set(out ${HAILSTONE_SHADER_OUT}/${name}.spv)
    if(HAILSTONE_GLSLC)
      set(cmd ${HAILSTONE_GLSLC} -fshader-stage=comp --target-env=vulkan1.2 -O ${defines}
              -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=${sharpen}
              -I ${HAILSTONE_FSR3_DIR}/gpu -I ${HAILSTONE_FSR3_DIR}/gpu/fsr3upscaler -o ${out} ${src})
    else()
      set(cmd ${HAILSTONE_GLSLANG} -V -S comp --target-env vulkan1.2 ${defines}
              -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=${sharpen}
              -I${HAILSTONE_FSR3_DIR}/gpu -I${HAILSTONE_FSR3_DIR}/gpu/fsr3upscaler -o ${out} ${src})
    endif()
    add_custom_command(OUTPUT ${out}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${HAILSTONE_SHADER_OUT}
      COMMAND ${cmd}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${HAILSTONE_SHADER_RUN}
      COMMAND ${CMAKE_COMMAND} -E copy ${out} ${HAILSTONE_SHADER_RUN}/${name}.spv
      DEPENDS ${src} ${HAILSTONE_FSR3_HEADERS}
      COMMENT "Compiling shader ${name}"
      VERBATIM)
    list(APPEND outputs ${out})
  endforeach()
  add_custom_target(${target} DEPENDS ${outputs})
endfunction()
