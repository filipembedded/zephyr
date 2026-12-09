/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "micro_speech.hpp"
#include "voice_led_data.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <tensorflow/lite/micro/examples/micro_speech/micro_model_settings.h>
#include <tensorflow/lite/micro/micro_interpreter.h>
#include <tensorflow/lite/micro/micro_mutable_op_resolver.h>

namespace {

constexpr size_t frame_samples = kAudioSampleFrequency * kFeatureDurationMs / 1000U;
constexpr size_t stride_samples = kAudioSampleFrequency * kFeatureStrideMs / 1000U;
constexpr size_t frames_per_inference = 5U;
constexpr size_t arena_size = 40U * 1024U;

static_assert(voice_sample_rate == kAudioSampleFrequency);
static_assert(voice_block_samples == stride_samples);
static_assert(stride_samples < frame_samples);

struct speech_runtime {
	tflite::MicroMutableOpResolver<18> frontend_ops;
	tflite::MicroMutableOpResolver<4> classifier_ops;
	alignas(16) uint8_t frontend_arena[arena_size];
	alignas(16) uint8_t classifier_arena[arena_size];
	tflite::MicroInterpreter frontend{tflite::GetModel(g_audio_preprocessor_int8_model_data),
					  frontend_ops, frontend_arena, sizeof(frontend_arena)};
	tflite::MicroInterpreter classifier{tflite::GetModel(g_micro_speech_quantized_model_data),
					    classifier_ops, classifier_arena,
					    sizeof(classifier_arena)};
	int16_t frame[frame_samples];
	int8_t features[kFeatureElementCount];
	size_t frame_fill;
	size_t next_feature;
	size_t feature_count;
	size_t frames_since_inference;
};

speech_runtime &runtime()
{
	static speech_runtime state;

	return state;
}

TfLiteStatus register_ops(speech_runtime &state)
{
	auto &frontend = state.frontend_ops;
	auto &classifier = state.classifier_ops;

	TF_LITE_ENSURE_STATUS(frontend.AddAdd());
	TF_LITE_ENSURE_STATUS(frontend.AddCast());
	TF_LITE_ENSURE_STATUS(frontend.AddConcatenation());
	TF_LITE_ENSURE_STATUS(frontend.AddDiv());
	TF_LITE_ENSURE_STATUS(frontend.AddEnergy());
	TF_LITE_ENSURE_STATUS(frontend.AddFftAutoScale());
	TF_LITE_ENSURE_STATUS(frontend.AddFilterBank());
	TF_LITE_ENSURE_STATUS(frontend.AddFilterBankLog());
	TF_LITE_ENSURE_STATUS(frontend.AddFilterBankSpectralSubtraction());
	TF_LITE_ENSURE_STATUS(frontend.AddFilterBankSquareRoot());
	TF_LITE_ENSURE_STATUS(frontend.AddMaximum());
	TF_LITE_ENSURE_STATUS(frontend.AddMinimum());
	TF_LITE_ENSURE_STATUS(frontend.AddMul());
	TF_LITE_ENSURE_STATUS(frontend.AddPCAN());
	TF_LITE_ENSURE_STATUS(frontend.AddReshape());
	TF_LITE_ENSURE_STATUS(frontend.AddRfft());
	TF_LITE_ENSURE_STATUS(frontend.AddStridedSlice());
	TF_LITE_ENSURE_STATUS(frontend.AddWindow());

	TF_LITE_ENSURE_STATUS(classifier.AddDepthwiseConv2D());
	TF_LITE_ENSURE_STATUS(classifier.AddFullyConnected());
	TF_LITE_ENSURE_STATUS(classifier.AddReshape());
	return classifier.AddSoftmax();
}

bool tensor_matches(const TfLiteTensor *tensor, TfLiteType type, size_t bytes)
{
	return tensor != nullptr && tensor->type == type && tensor->bytes == bytes;
}

int classify(speech_runtime &state, speech_prediction &prediction)
{
	int8_t *input = state.classifier.input(0)->data.int8;
	const size_t tail_bytes = (kFeatureCount - state.next_feature) * kFeatureSize;

	/* Put the oldest frame at the start of the classifier input. */
	std::memcpy(input, state.features + state.next_feature * kFeatureSize, tail_bytes);
	std::memcpy(input + tail_bytes, state.features, state.next_feature * kFeatureSize);

	if (state.classifier.Invoke() != kTfLiteOk) {
		return -EIO;
	}

	const TfLiteTensor *output = state.classifier.output(0);
	const int8_t *scores = output->data.int8;
	const size_t best = std::max_element(scores, scores + kCategoryCount) - scores;
	const float percent = (scores[best] - output->params.zero_point) *
			      output->params.scale * 100.0F;

	prediction.label = static_cast<speech_label>(best);
	prediction.confidence_percent = static_cast<uint8_t>(std::clamp(percent, 0.0F, 100.0F));
	return 1;
}

} /* namespace */

int micro_speech_init()
{
	auto &state = runtime();

	if (tflite::GetModel(g_audio_preprocessor_int8_model_data)->version() !=
	    TFLITE_SCHEMA_VERSION ||
	    tflite::GetModel(g_micro_speech_quantized_model_data)->version() !=
	    TFLITE_SCHEMA_VERSION) {
		return -EINVAL;
	}

	if (register_ops(state) != kTfLiteOk ||
	    state.frontend.AllocateTensors() != kTfLiteOk ||
	    state.classifier.AllocateTensors() != kTfLiteOk) {
		return -EIO;
	}

	if (!tensor_matches(state.frontend.input(0), kTfLiteInt16, sizeof(state.frame)) ||
	    !tensor_matches(state.frontend.output(0), kTfLiteInt8, kFeatureSize) ||
	    !tensor_matches(state.classifier.input(0), kTfLiteInt8, sizeof(state.features)) ||
	    !tensor_matches(state.classifier.output(0), kTfLiteInt8, kCategoryCount)) {
		return -EINVAL;
	}

	return 0;
}

int micro_speech_reset_stream()
{
	auto &state = runtime();

	state.frame_fill = 0U;
	state.next_feature = 0U;
	state.feature_count = 0U;
	state.frames_since_inference = 0U;
	return state.frontend.Reset() == kTfLiteOk ? 0 : -EIO;
}

int micro_speech_push(const int16_t *samples, size_t count, speech_prediction &prediction,
		      bool allow_inference)
{
	auto &state = runtime();

	if (count == 0U || count > voice_block_samples) {
		return -EINVAL;
	}

	const size_t take = std::min(count, frame_samples - state.frame_fill);

	std::memcpy(state.frame + state.frame_fill, samples, take * sizeof(*samples));
	state.frame_fill += take;
	if (state.frame_fill < frame_samples) {
		return 0;
	}

	std::memcpy(state.frontend.input(0)->data.i16, state.frame, sizeof(state.frame));
	if (state.frontend.Invoke() != kTfLiteOk) {
		return -EIO;
	}
	std::memcpy(state.features + state.next_feature * kFeatureSize,
		    state.frontend.output(0)->data.int8, kFeatureSize);
	state.next_feature = (state.next_feature + 1U) % kFeatureCount;

	/* Keep the 10 ms overlap and any samples that belong to the next frame. */
	std::memmove(state.frame, state.frame + stride_samples,
		     (frame_samples - stride_samples) * sizeof(*samples));
	std::memcpy(state.frame + frame_samples - stride_samples, samples + take,
		    (count - take) * sizeof(*samples));
	state.frame_fill = frame_samples - stride_samples + count - take;

	state.feature_count = std::min(state.feature_count + 1U,
				       static_cast<size_t>(kFeatureCount));
	state.frames_since_inference = std::min(state.frames_since_inference + 1U,
						frames_per_inference);
	if (!allow_inference || state.feature_count < kFeatureCount ||
	    state.frames_since_inference < frames_per_inference) {
		return 0;
	}

	state.frames_since_inference = 0U;
	return classify(state, prediction);
}
