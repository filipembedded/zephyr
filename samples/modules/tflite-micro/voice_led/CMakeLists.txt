# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(voice_led)

option(VOICE_LED_SELF_TEST "Run inference on the upstream Micro Speech fixtures" OFF)

if(NOT ZEPHYR_TFLITE_MICRO_MODULE_DIR)
  message(FATAL_ERROR
    "Enable the optional tflite-micro project in this west workspace:\n"
    "  west config --local manifest.project-filter -- +tflite-micro\n"
    "  west update tflite-micro"
  )
endif()

set(tflm_dir "${ZEPHYR_TFLITE_MICRO_MODULE_DIR}")
set(micro_speech_dir "${tflm_dir}/tensorflow/lite/micro/examples/micro_speech")
if(NOT EXISTS "${micro_speech_dir}/models/audio_preprocessor_int8.tflite" OR
   NOT EXISTS "${micro_speech_dir}/models/micro_speech_quantized.tflite")
  message(FATAL_ERROR "Micro Speech models are missing. Run: west update tflite-micro")
endif()

set(no_threadsafe_statics $<TARGET_PROPERTY:compiler-cpp,no_threadsafe_statics>)
zephyr_compile_options($<$<COMPILE_LANGUAGE:CXX>:${no_threadsafe_statics}>)

# The Zephyr TFLM module provides the core library, Window, and RFFT.
# Add the remaining signal kernels needed by the Micro Speech audio model.
target_sources(app PRIVATE
  src/main.cpp
  src/micro_speech.cpp
  ${tflm_dir}/signal/micro/kernels/energy.cc
  ${tflm_dir}/signal/micro/kernels/fft_auto_scale_common.cc
  ${tflm_dir}/signal/micro/kernels/fft_auto_scale_kernel.cc
  ${tflm_dir}/signal/micro/kernels/filter_bank.cc
  ${tflm_dir}/signal/micro/kernels/filter_bank_log.cc
  ${tflm_dir}/signal/micro/kernels/filter_bank_spectral_subtraction.cc
  ${tflm_dir}/signal/micro/kernels/filter_bank_square_root.cc
  ${tflm_dir}/signal/micro/kernels/filter_bank_square_root_common.cc
  ${tflm_dir}/signal/micro/kernels/pcan.cc
  ${tflm_dir}/signal/src/energy.cc
  ${tflm_dir}/signal/src/fft_auto_scale.cc
  ${tflm_dir}/signal/src/filter_bank.cc
  ${tflm_dir}/signal/src/filter_bank_log.cc
  ${tflm_dir}/signal/src/filter_bank_spectral_subtraction.cc
  ${tflm_dir}/signal/src/filter_bank_square_root.cc
  ${tflm_dir}/signal/src/log.cc
  ${tflm_dir}/signal/src/max_abs.cc
  ${tflm_dir}/signal/src/msb_32.cc
  ${tflm_dir}/signal/src/msb_64.cc
  ${tflm_dir}/signal/src/pcan_argc_fixed.cc
  ${tflm_dir}/signal/src/square_root_32.cc
  ${tflm_dir}/signal/src/square_root_64.cc
)

set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${generated_dir}")
target_include_directories(app PRIVATE "${generated_dir}")

foreach(model audio_preprocessor_int8 micro_speech_quantized)
  generate_inc_file_for_target(app
    "${micro_speech_dir}/models/${model}.tflite"
    "${generated_dir}/${model}.inc"
  )
endforeach()

set(data_header [=[#pragma once

#include <cstdint>

alignas(16) inline constexpr std::uint8_t g_audio_preprocessor_int8_model_data[] = {
#include "audio_preprocessor_int8.inc"
};

alignas(16) inline constexpr std::uint8_t g_micro_speech_quantized_model_data[] = {
#include "micro_speech_quantized.inc"
};
]=])

if(VOICE_LED_SELF_TEST)
  target_compile_definitions(app PRIVATE VOICE_LED_SELF_TEST)
  foreach(fixture yes no noise silence)
    # The pinned fixtures have the standard 44-byte PCM WAV header.
    generate_inc_file_for_target(app
      "${micro_speech_dir}/testdata/${fixture}_1000ms.wav"
      "${generated_dir}/${fixture}_1000ms.inc"
      --offset 44 --length 32000
    )
    string(APPEND data_header
      "\nalignas(2) inline constexpr std::uint8_t g_${fixture}_1000ms_audio_data[] = {\n"
      "#include \"${fixture}_1000ms.inc\"\n"
      "};\n"
    )
  endforeach()
endif()

file(GENERATE OUTPUT "${generated_dir}/voice_led_data.hpp" CONTENT "${data_header}")
