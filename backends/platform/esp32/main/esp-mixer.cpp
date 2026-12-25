/* ScummVM - Graphic Adventure Engine
 *
 * ScummVM is the legal property of its developers, whose names
 * are too numerous to list here. Please refer to the COPYRIGHT
 * file distributed with this source distribution.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#define FORBIDDEN_SYMBOL_ALLOW_ALL

#include "common/scummsys.h"

#include "esp-mixer.h"
#include "common/system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tablet_audio.h"

#define TAG "EspMixerManager"

//audio task, suspended by scummvm_stop_tasks() (USB storage mode)
TaskHandle_t g_esp_audio_task = NULL;
//for the dev link "eng" command
volatile uint32_t g_esp_mix_calls = 0;
volatile bool g_esp_audio_suspended = false;

void EspMixerManager::audioTaskStub(void *param) {
	EspMixerManager *obj=(EspMixerManager*)param;
	obj->audioTask();
}

void EspMixerManager::audioTask() {
	byte *buf=(byte*)heap_caps_calloc(_bufSize, 1, MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
	int64_t frame_time_us=((int64_t)(_bufSize/4)*1000000ULL)/(int64_t)_freq;
	int64_t warn_time=0;
	int overruns=0;
	while(1) {
		if (!_audioSuspended) {
			int64_t t=esp_timer_get_time();
			_mixer->mixCallback(buf, _bufSize);
			g_esp_mix_calls=g_esp_mix_calls+1;
			int64_t now=esp_timer_get_time();
			t=now-t;
			if (t > frame_time_us) {
				//The block is still played (dropping it would add a second gap). Warn at most every 5 s.
				overruns++;
				if (now-warn_time>5000000) {
					ESP_LOGW(TAG, "Audio frame calc overrun: took %d us to calc %d us worth of audio (%d overruns in the last 5 s)",
						(int)t, (int)frame_time_us, overruns);
					warn_time=now;
					overruns=0;
				}
			}
		} else {
			memset(buf, 0, _bufSize);
		}
		if (tablet_audio_available()) {
			//Blocks until the I2S DMA takes the samples; this paces the loop
			tablet_audio_write(buf, _bufSize);
		} else {
			//No audio output on this board: keep the mixer running in real time
			vTaskDelay(pdMS_TO_TICKS(frame_time_us/1000));
		}
	}
}


EspMixerManager::EspMixerManager(int freq, int bufSize)
	:
	_freq(freq),
	_bufSize(bufSize) {
}

EspMixerManager::~EspMixerManager() {
}

void EspMixerManager::init() {
	_mixer = new Audio::MixerImpl(_freq);
	assert(_mixer);

	//Volume and speaker/headphones are set from the on-board menu settings (tablet_settings)
	esp_err_t ret=tablet_audio_init(_freq);
	if (ret!=ESP_OK) ESP_LOGW(TAG, "No audio output (%s)", esp_err_to_name(ret));

	//Core 1: core 0 is busy with ScummVM and the graphics (audio overruns there). The mixer does no
	//cache maintenance, so it does not hold off the LCD interrupts on core 1.
	xTaskCreatePinnedToCore(audioTaskStub, "audio", 1024*16, (void*)this, 7, &g_esp_audio_task, 1);

	_mixer->setReady(true);
}

void EspMixerManager::suspendAudio() {
	_audioSuspended = true;
	g_esp_audio_suspended = true;
}

int EspMixerManager::resumeAudio() {
	if (!_audioSuspended)
		return -2;

	_audioSuspended = false;
	g_esp_audio_suspended = false;
	return 0;
}

