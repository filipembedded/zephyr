/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SAMPLES_MODULES_TFLITE_MICRO_VOICE_LED_MICRO_SPEECH_HPP_
#define ZEPHYR_SAMPLES_MODULES_TFLITE_MICRO_VOICE_LED_MICRO_SPEECH_HPP_

#include <cstddef>
#include <cstdint>

inline constexpr uint32_t voice_sample_rate = 16000U;
inline constexpr size_t voice_block_samples = voice_sample_rate / 50U;

enum class speech_label : uint8_t {
	silence,
	unknown,
	yes,
	no,
};

struct speech_prediction {
	speech_label label;
	uint8_t confidence_percent;
};

int micro_speech_init();
int micro_speech_reset_stream();

/* Feed up to one 20 ms block. Returns 1 for a prediction, 0 to keep
 * collecting audio, or a negative error.
 */
int micro_speech_push(const int16_t *samples, size_t count, speech_prediction &prediction,
		      bool allow_inference);

#endif /* ZEPHYR_SAMPLES_MODULES_TFLITE_MICRO_VOICE_LED_MICRO_SPEECH_HPP_ */
