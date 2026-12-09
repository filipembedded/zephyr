/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "micro_speech.hpp"

#include <cerrno>
#include <cstring>

#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

#if defined(VOICE_LED_SELF_TEST)
#include "voice_led_data.hpp"
#include <zephyr/sys/byteorder.h>
#else
#include <zephyr/audio/dmic.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#endif

LOG_MODULE_REGISTER(voice_led);

namespace {

constexpr uint8_t min_confidence_percent = 80U;
const gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

int handle_audio(const int16_t *samples, size_t count, bool &led_on, bool allow_inference)
{
	speech_prediction prediction;
	const int rc = micro_speech_push(samples, count, prediction, allow_inference);

	if (rc <= 0) {
		return rc;
	}

	if (prediction.confidence_percent < min_confidence_percent ||
	    (prediction.label != speech_label::yes && prediction.label != speech_label::no)) {
		return 0;
	}

	const bool turn_on = prediction.label == speech_label::yes;

	if (turn_on == led_on) {
		return 0;
	}

	const int gpio_rc = gpio_pin_set_dt(&led, turn_on);

	if (gpio_rc < 0) {
		return gpio_rc;
	}

	led_on = turn_on;
	LOG_INF("%s (%u%%): LED %s", turn_on ? "YES" : "NO",
		static_cast<unsigned int>(prediction.confidence_percent),
		turn_on ? "on" : "off");
	return 0;
}

#if defined(VOICE_LED_SELF_TEST)

int run_demo()
{
	struct fixture {
		const uint8_t *pcm;
		size_t bytes;
		bool expected_led;
		bool hold_state;
	};
	const fixture clips[] = {
		{g_yes_1000ms_audio_data, sizeof(g_yes_1000ms_audio_data), true, false},
		{g_silence_1000ms_audio_data, sizeof(g_silence_1000ms_audio_data), true, true},
		{g_noise_1000ms_audio_data, sizeof(g_noise_1000ms_audio_data), true, true},
		{g_no_1000ms_audio_data, sizeof(g_no_1000ms_audio_data), false, false},
	};
	bool led_on = false;
	int16_t samples[voice_block_samples];

	for (const auto &clip : clips) {
		const size_t block_bytes = sizeof(samples);

		if (clip.bytes % block_bytes != 0U) {
			return -EINVAL;
		}

		for (size_t offset = 0U; offset < clip.bytes; offset += block_bytes) {
			for (size_t i = 0U; i < voice_block_samples; ++i) {
				samples[i] = static_cast<int16_t>(
					sys_get_le16(clip.pcm + offset + i * sizeof(int16_t)));
			}

			const int rc = handle_audio(samples, voice_block_samples, led_on, true);
			if (rc < 0) {
				return rc;
			}
			if (clip.hold_state && led_on != clip.expected_led) {
				return -EIO;
			}
		}

		if (led_on != clip.expected_led || gpio_pin_get_dt(&led) != clip.expected_led) {
			return -EIO;
		}
	}

	LOG_INF("Voice LED fixtures passed");
	return 0;
}

#else

constexpr size_t block_bytes = voice_block_samples * sizeof(int16_t);
constexpr size_t slab_alignment = MAX(4U, CONFIG_DCACHE_LINE_SIZE);
constexpr int32_t read_timeout_ms = 1000;
constexpr size_t capture_queue_blocks = 32U;
constexpr size_t inference_backlog_limit = 5U;

struct pcm_block {
	uint32_t sequence;
	bool stop;
	int16_t samples[voice_block_samples];
};

/* Allow space for a full driver queue, the active buffer and the reader's buffer. */
K_MEM_SLAB_DEFINE_STATIC(pcm_slab, block_bytes, CONFIG_AUDIO_DMIC_STM32_QUEUE_SIZE + 2,
			 slab_alignment);
K_MSGQ_DEFINE_STATIC_TYPE(pcm_queue, pcm_block, capture_queue_blocks);
static K_THREAD_STACK_DEFINE(inference_stack, CONFIG_MAIN_STACK_SIZE);

static k_thread inference_thread;
static atomic_t inference_error;

void run_inference(void *, void *, void *)
{
	bool led_on = false;
	uint32_t next_sequence = 0U;
	pcm_block block;

	while (true) {
		int rc = k_msgq_get(&pcm_queue, &block, K_FOREVER);

		if (rc == -ENOMSG) {
			continue;
		}
		if (rc < 0 || block.stop) {
			atomic_set(&inference_error, rc);
			return;
		}

		if (block.sequence != next_sequence) {
			LOG_WRN("PCM backlog overrun, restarting audio history");
			rc = micro_speech_reset_stream();
			if (rc < 0) {
				atomic_set(&inference_error, rc);
				return;
			}
		}

		next_sequence = block.sequence + 1U;
		const bool caught_up = k_msgq_num_used_get(&pcm_queue) <= inference_backlog_limit;

		rc = handle_audio(block.samples, voice_block_samples, led_on, caught_up);
		if (rc < 0) {
			atomic_set(&inference_error, rc);
			return;
		}
	}
}

int run_demo()
{
	const device *const mic = DEVICE_DT_GET(DT_ALIAS(dmic0));
	pcm_stream_cfg stream{};
	dmic_cfg cfg{};
	pcm_block block{};

	if (!device_is_ready(mic)) {
		return -ENODEV;
	}

	stream.pcm_rate = voice_sample_rate;
	stream.pcm_width = 16;
	stream.block_size = block_bytes;
	stream.mem_slab = &pcm_slab;

	cfg.io.min_pdm_clk_freq = 1000000U;
	cfg.io.max_pdm_clk_freq = 3500000U;
	cfg.io.min_pdm_clk_dc = 40;
	cfg.io.max_pdm_clk_dc = 60;
	cfg.streams = &stream;
	cfg.channel.req_num_streams = 1;
	cfg.channel.req_num_chan = 1;
	cfg.channel.req_chan_map_lo = dmic_build_channel_map(0, 0, PDM_CHAN_LEFT);

	int rc = dmic_configure(mic, &cfg);

	if (rc < 0) {
		return rc;
	}

	rc = dmic_trigger(mic, DMIC_TRIGGER_START);
	if (rc < 0) {
		return rc;
	}

	/* Capture runs in main at a higher priority than inference. */
	const k_tid_t worker =
		k_thread_create(&inference_thread, inference_stack,
				K_THREAD_STACK_SIZEOF(inference_stack), run_inference, nullptr,
				nullptr, nullptr, K_PRIO_PREEMPT(CONFIG_MAIN_THREAD_PRIORITY + 1),
				0, K_NO_WAIT);

	LOG_INF("Say YES or NO");
	while (true) {
		void *buffer;
		size_t size;

		rc = atomic_get(&inference_error);
		if (rc < 0) {
			break;
		}

		rc = dmic_read(mic, 0, &buffer, &size, read_timeout_ms);
		if (rc < 0) {
			break;
		}

		if (size != block_bytes) {
			k_mem_slab_free(&pcm_slab, buffer);
			rc = -EMSGSIZE;
			break;
		}

		std::memcpy(block.samples, buffer, block_bytes);
		k_mem_slab_free(&pcm_slab, buffer);

		rc = k_msgq_put(&pcm_queue, &block, K_NO_WAIT);
		if (rc == -ENOMSG) {
			/* Prefer current audio over an old backlog. The sequence exposes the gap. */
			k_msgq_purge(&pcm_queue);
			rc = k_msgq_put(&pcm_queue, &block, K_NO_WAIT);
		}
		if (rc < 0) {
			break;
		}
		block.sequence++;
	}

	const int stop_rc = dmic_trigger(mic, DMIC_TRIGGER_STOP);

	if (stop_rc < 0) {
		LOG_ERR("Could not stop DMIC: %d", stop_rc);
	}

	block.stop = true;
	k_msgq_purge(&pcm_queue);
	const int queue_rc = k_msgq_put(&pcm_queue, &block, K_NO_WAIT);

	if (queue_rc < 0) {
		LOG_ERR("Could not stop inference: %d", queue_rc);
		return rc;
	}

	const int join_rc = k_thread_join(worker, K_FOREVER);

	if (join_rc < 0) {
		LOG_ERR("Could not join inference thread: %d", join_rc);
	}
	return rc;
}

#endif

} /* namespace */

int main()
{
	if (!gpio_is_ready_dt(&led)) {
		LOG_ERR("LED GPIO is unavailable");
		return 0;
	}

	int rc = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	if (rc < 0) {
		LOG_ERR("Could not configure LED: %d", rc);
		return 0;
	}

	rc = micro_speech_init();
	if (rc < 0) {
		LOG_ERR("Could not initialize Micro Speech: %d", rc);
		return 0;
	}

	rc = run_demo();
	if (rc < 0) {
		LOG_ERR("Voice LED stopped: %d", rc);
	}
	return 0;
}
