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

#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "posixesp-fs-factory.h"

#define TAG "main"

#include "../../../../../config.h"

#include "common/scummsys.h"

#include "backends/modular-backend.h"
#include "esp-mutex.h"
#include "base/main.h"
#include "backends/saves/default/default-saves.h"
#include "backends/timer/default/default-timer.h"
#include "backends/events/default/default-events.h"
#include "common/config-manager.h"
#include "esp-graphics.h"
#include "esp-mixer.h"
#include "gui/debugger.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "engines/engine.h"
#include "mmc.h"
#include "tablet_hw.h"
#include "tablet_lcd.h"
#include "tablet_settings.h"
#include "tablet_ui.h"
#include "tablet_usb_console.h"
#include "tablet_crash.h"
#include "tablet_devlink.h"
#include "common/keyboard.h"
#include "audio/mixer.h"

class OSystem_esp32 : public ModularMixerBackend, public ModularGraphicsBackend, Common::EventSource {
public:
	OSystem_esp32(bool silenceLogs);
	virtual ~OSystem_esp32();

	virtual void initBackend();

	virtual bool pollEvent(Common::Event &event);

	virtual Common::MutexInternal *createMutex();
	virtual uint32 getMillis(bool skipRecord = false);
	virtual void delayMillis(uint msecs);
	virtual void getTimeAndDate(TimeDate &td, bool skipRecord = false) const;

	virtual void quit();

	virtual void logMessage(LogMessageType::Type type, const char *message);

	virtual void addSysArchivesToSearchSet(Common::SearchSet &s, int priority);

protected:
	virtual Common::Path getDefaultConfigFileName() override;
	virtual Common::Path getDefaultLogFileName() override;

private:
	timeval _startTime;
	bool _silenceLogs;
	int _was_touched;
	bool _mousedown_queued;
	Common::Point _last_mouse_pos;
	int64_t _last_ts_time_us;
	bool _ui_was_active;
	PauseToken _ui_pause;
	bool _ui_paused;
};

OSystem_esp32::OSystem_esp32(bool silenceLogs) :
	_silenceLogs(silenceLogs) {
	_fsFactory = new POSIXESPFilesystemFactory();
	_last_ts_time_us = 0;
	_was_touched = 0;
	_mousedown_queued = false;
	_ui_was_active = false;
	_ui_paused = false;
}

OSystem_esp32::~OSystem_esp32() {
}


void OSystem_esp32::initBackend() {
	gettimeofday(&_startTime, 0);

	_timerManager = new DefaultTimerManager();
	_eventManager = new DefaultEventManager(this);
	_savefileManager = new DefaultSaveFileManager();
	EspGraphicsManager *gfx = new EspGraphicsManager();
	_graphicsManager = gfx;
	gfx->init();
	//22050 Hz: half the mixing work of 44.1 kHz (the mixer overran its time on the busy cores);
	//most games produce 11..22 kHz audio anyway. 2048 bytes = 512 stereo frames = 23 ms.
	_mixerManager = new EspMixerManager(22050, 2048);
	_mixerManager->init();

	ConfMan.registerDefault("extrapath", Common::Path("/sdcard/scummvm/extras/"));
	ConfMan.registerDefault("iconspath", Common::Path("/sdcard/scummvm/icons/"));
	ConfMan.registerDefault("pluginspath", Common::Path("/sdcard/scummvm/plugins/"));
	ConfMan.registerDefault("savepath", Common::Path("/sdcard/scummvm/saves/"));
	ConfMan.registerDefault("themepath", Common::Path("/sdcard/scummvm/themes/"));

	BaseBackend::initBackend();
}

//Keys from the development link (tablet_devlink.c): name -> ScummVM key, queued for pollEvent()
struct DevKey { Common::KeyCode code; uint16 ascii; };
static portMUX_TYPE s_devkey_mux=portMUX_INITIALIZER_UNLOCKED;
static DevKey s_devkeys[16];
static unsigned s_devkey_head, s_devkey_tail;	//under s_devkey_mux

extern volatile uint32_t g_esp_mix_calls;
extern volatile bool g_esp_audio_suspended;

extern "C" void tablet_devlink_engine_state(char *buf, int len) {
	Audio::Mixer *m=g_system ? g_system->getMixer() : nullptr;
	snprintf(buf, len, "engine=%s paused=%d quit=%d ui=%d millis=%u mixer_ready=%d audio_suspended=%d mix_calls=%u",
		g_engine ? "yes" : "no", g_engine ? (int)g_engine->isPaused() : -1, g_engine ? (int)g_engine->shouldQuit() : -1,
		(int)tablet_ui_active(), (unsigned)(g_system ? g_system->getMillis() : 0), m ? (int)m->isReady() : -1,
		(int)g_esp_audio_suspended, (unsigned)g_esp_mix_calls);
}

extern "C" bool tablet_devlink_key(const char *name) {
	static const struct { const char *name; Common::KeyCode code; uint16 ascii; } names[]={
		{"esc", Common::KEYCODE_ESCAPE, Common::ASCII_ESCAPE}, {"enter", Common::KEYCODE_RETURN, Common::ASCII_RETURN},
		{"space", Common::KEYCODE_SPACE, ' '}, {"backspace", Common::KEYCODE_BACKSPACE, Common::ASCII_BACKSPACE},
		{"tab", Common::KEYCODE_TAB, Common::ASCII_TAB}, {"up", Common::KEYCODE_UP, 0}, {"down", Common::KEYCODE_DOWN, 0},
		{"left", Common::KEYCODE_LEFT, 0}, {"right", Common::KEYCODE_RIGHT, 0},
	};
	DevKey k={Common::KEYCODE_INVALID, 0};
	for (const auto &n : names) if (!strcmp(name, n.name)) { k.code=n.code; k.ascii=n.ascii; }
	if (k.code==Common::KEYCODE_INVALID && (name[0]=='f' || name[0]=='F') && name[1]>='1' && name[1]<='9') {
		int f=atoi(name+1);
		if (f>=1 && f<=12) { k.code=(Common::KeyCode)(Common::KEYCODE_F1+f-1); k.ascii=Common::ASCII_F1+f-1; }
	}
	if (k.code==Common::KEYCODE_INVALID && name[0] && !name[1]) {
		char c=name[0];
		if (c>='A' && c<='Z') c=c-'A'+'a';
		if ((c>='a' && c<='z') || (c>='0' && c<='9')) { k.code=(Common::KeyCode)c; k.ascii=name[0]; }
	}
	if (k.code==Common::KEYCODE_INVALID) return false;
	bool ok=false;
	portENTER_CRITICAL(&s_devkey_mux);
	if (s_devkey_head-s_devkey_tail<16) { s_devkeys[s_devkey_head++%16]=k; ok=true; }
	portEXIT_CRITICAL(&s_devkey_mux);
	return ok;
}

bool OSystem_esp32::pollEvent(Common::Event &event) {
	((DefaultTimerManager *)getTimerManager())->checkTimers();

	event.type=Common::EVENT_INVALID;

	//The on-board menu (menu button) pauses the engine while it is open
	bool ui=tablet_ui_active();
	if (ui!=_ui_was_active) {
		_ui_was_active=ui;
		if (ui) {
			if (g_engine) {
				_ui_pause=g_engine->pauseEngine();
				_ui_paused=true;
			}
		} else if (_ui_paused) {
			//only if a game was paused: clear() on an empty token is an error() (crashed when the
			//menu was closed in the launcher, where there is no engine)
			_ui_pause.clear();
			_ui_paused=false;
		}
		_mousedown_queued=false;
		if (ui && _was_touched==1) {
			//finger was down when the menu opened: release it
			_was_touched=0;
			event.type=Common::EVENT_LBUTTONUP;
			event.mouse=_last_mouse_pos;
			return true;
		}
		_was_touched=0;
	}
	if (ui) return false;
	//Picture mode picked in the on-board menu (applied once it is closed, so that the next frame is
	//not dropped): ScummVM's own settings, for the running game or else globally
	int pic=tablet_ui_take_picture();
	if (pic>=0) {
		const Common::String &dom=(g_engine && !ConfMan.getActiveDomainName().empty())
			? ConfMan.getActiveDomainName() : Common::ConfigManager::kApplicationDomain;
		if (pic==TABLET_PICTURE_FULL) {
			ConfMan.set("stretch_mode", "stretch", dom);
			OSystem::setStretchMode("stretch");
		} else {
			ConfMan.set("stretch_mode", "fit", dom);
			ConfMan.setBool("aspect_ratio", pic==TABLET_PICTURE_4_3, dom);
			OSystem::setStretchMode("fit");
			setFeatureState(OSystem::kFeatureAspectRatioCorrection, pic==TABLET_PICTURE_4_3);
		}
		ConfMan.flushToDisk();
	}
	//development link keys: down now, up on the next poll
	static DevKey s_key_up={Common::KEYCODE_INVALID, 0};
	if (s_key_up.code!=Common::KEYCODE_INVALID) {
		event.type=Common::EVENT_KEYUP;
		event.kbd=Common::KeyState(s_key_up.code, s_key_up.ascii);
		s_key_up.code=Common::KEYCODE_INVALID;
		return true;
	}
	DevKey k={Common::KEYCODE_INVALID, 0};
	portENTER_CRITICAL(&s_devkey_mux);
	if (s_devkey_tail!=s_devkey_head) k=s_devkeys[s_devkey_tail++%16];
	portEXIT_CRITICAL(&s_devkey_mux);
	if (k.code!=Common::KEYCODE_INVALID) {
		event.type=Common::EVENT_KEYDOWN;
		event.kbd=Common::KeyState(k.code, k.ascii);
		s_key_up=k;
		return true;
	}
	if (_mousedown_queued) {
		event.type = Common::EVENT_LBUTTONDOWN;
		event.mouse = _last_mouse_pos;	//engines take the click position from this event
		_mousedown_queued=false;
		return true;
	}

	if ((esp_timer_get_time()-_last_ts_time_us)>(1000000/60)) {
		_last_ts_time_us=esp_timer_get_time();
		Common::Point pos;
		EspGraphicsManager *gfx=(EspGraphicsManager *)_graphicsManager;
		int touched=gfx->getTouch(pos);
		if (touched>2) touched=2;
		if (touched==1) {
			if (_was_touched==0) _mousedown_queued=true;
//			ESP_LOGI(TAG, "ts %d,%d", pos.x, pos.y);
			event.type = Common::EVENT_MOUSEMOVE;
			event.mouse = pos;
			_last_mouse_pos = pos;
		} else if (touched==0 && _was_touched==1) {
//			ESP_LOGI(TAG, "ts up");
			event.type = Common::EVENT_LBUTTONUP;
			event.mouse = _last_mouse_pos;
		} else if (touched==2 && _was_touched!=2) {
			event.type = Common::EVENT_VIRTUAL_KEYBOARD;
		}
		_was_touched=touched;
		if (event.type!=Common::EVENT_INVALID) return true;
	}

	return false;
}

Common::MutexInternal *OSystem_esp32::createMutex() {
	return createEspMutexInternal();
}

uint32 OSystem_esp32::getMillis(bool skipRecord) {
	uint64_t t_us=esp_timer_get_time();
	return (uint32)(t_us/1000ULL);
}

void OSystem_esp32::delayMillis(uint msecs) {
//	ESP_LOGI(TAG, "delayMillis %d", msecs);
	vTaskDelay(pdMS_TO_TICKS(msecs));
}

void OSystem_esp32::getTimeAndDate(TimeDate &td, bool skipRecord) const {
	time_t curTime = time(0);
	struct tm t = *localtime(&curTime);
	td.tm_sec = t.tm_sec;
	td.tm_min = t.tm_min;
	td.tm_hour = t.tm_hour;
	td.tm_mday = t.tm_mday;
	td.tm_mon = t.tm_mon;
	td.tm_year = t.tm_year;
	td.tm_wday = t.tm_wday;
}

void OSystem_esp32::quit() {
	exit(0);
}

void OSystem_esp32::logMessage(LogMessageType::Type type, const char *message) {
	if (_silenceLogs)
		return;

	FILE *output = 0;

	if (type == LogMessageType::kInfo || type == LogMessageType::kDebug)
		output = stdout;
	else
		output = stderr;

	fputs(message, output);
	fflush(output);
}

void OSystem_esp32::addSysArchivesToSearchSet(Common::SearchSet &s, int priority) {
	s.add("engine-data", new Common::FSDirectory("/sdcard/scummvm/", 4), priority);
	s.add("gui/themes", new Common::FSDirectory("/sdcard/scummvm/", 4), priority);
}

Common::Path OSystem_esp32::getDefaultConfigFileName() {
	return "/sdcard/scummvm/scummvm.ini";
}

Common::Path OSystem_esp32::getDefaultLogFileName() {
	return "/sdcard/scummvm/scummvm.log";
}

OSystem *OSystem_esp32_create(bool silenceLogs) {
	return new OSystem_esp32(silenceLogs);
}

extern "C" {

void main_task(void *param) {
	// Invoke the actual ScummVM main entry point:
//	const char *argv[]={"scummvm", "-d", "11"};
	const char *argv[]={"scummvm"};
	int res = scummvm_main(sizeof(argv)/sizeof(argv[0]), argv);
	ESP_LOGW(TAG, "Scummvm_main done");
	g_system->destroy();
}

static void log_internal_heap(const char *when) {
	ESP_LOGI(TAG, "Internal RAM %s: %u bytes free (DMA capable %u, largest block %u), PSRAM %u KiB free", when,
		(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
		(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA),
		(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA),
		(unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)/1024));
}

//Logs the first failed allocations (size and caps), to find the next memory shortage quickly
static void alloc_failed_hook(size_t size, uint32_t caps, const char *function_name) {
	static int count;
	if (count++ < 10) {
		esp_rom_printf("Allocation failed: %u bytes, caps 0x%x, in %s (internal free %u, largest %u)\n",
			(unsigned)size, (unsigned)caps, function_name ? function_name : "?",
			(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
			(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
	}
}

static TaskHandle_t s_main_task;
extern TaskHandle_t g_esp_audio_task;

//USB storage mode (tablet_otg.c): ScummVM must no longer touch the SD card
void scummvm_stop_tasks(void) {
	if (g_esp_audio_task) vTaskSuspend(g_esp_audio_task);
	if (s_main_task) vTaskSuspend(s_main_task);
}

int app_main() {
	heap_caps_register_failed_alloc_callback(alloc_failed_hook);

	//Keep the board powered after the power button is released
	tablet_power_hold();

	esp_err_t ret=tablet_lcd_init();
	if (ret!=ESP_OK) {
		ESP_LOGE(TAG, "Display init failed (%s), halted", esp_err_to_name(ret));
		return 0;
	}

	//Boot status on the display (board v1.2 has no usable early console): menu buffer, backlight on
	if (tablet_ui_init()!=ESP_OK) ESP_LOGW(TAG, "On-board menu not available");
	tablet_backlight_set(80);
	static const char *const reset_names[]={"unknown", "power on", "external", "software", "panic",
		"interrupt watchdog", "task watchdog", "watchdog", "deep sleep", "brownout", "SDIO", "USB",
		"JTAG", "eFuse error", "power glitch", "CPU lockup"};
	esp_reset_reason_t rr=esp_reset_reason();
	char status[192];
	const char *last=(unsigned)rr<sizeof(reset_names)/sizeof(reset_names[0]) ? reset_names[rr] : "?";
	ESP_LOGI(TAG, "Last reset: %s", last);
	//boot progress only in the log; errors that stop the boot go to the display (BOOT_ERROR)
#define BOOT_STATUS(...) do { \
		snprintf(status, sizeof(status), __VA_ARGS__); \
		ESP_LOGI(TAG, "%s", status); \
	} while (0)
#define BOOT_ERROR(...) do { \
		snprintf(status, sizeof(status), __VA_ARGS__); \
		ESP_LOGE(TAG, "%s", status); \
		tablet_ui_boot_text(status); \
	} while (0)

	//A crash in the previous run: show it for 15 s (no early console on board v1.2, and a crash loop
	//restarts too fast to attach one), before the USB console starts (it might be what crashed)
	static char crash_report[512];
	bool crashed=tablet_crash_take_report(crash_report, sizeof(crash_report));
	if (crashed) {
		ESP_LOGE(TAG, "%s", crash_report);
		tablet_ui_boot_text(crash_report);
		vTaskDelay(pdMS_TO_TICKS(15000));
	}

	//Board v1.2: from here on the log goes to the USB CDC-ACM port (high-speed USB). Only after
	//the LCD init: the two LCD bounce buffers need contiguous internal RAM that TinyUSB would split.
	BOOT_STATUS("Starting USB console...");
	esp_err_t usb_ret=tablet_usb_console_init();
	if (usb_ret!=ESP_OK && usb_ret!=ESP_ERR_NOT_SUPPORTED) {
		ESP_LOGW(TAG, "No USB console (%s)", esp_err_to_name(usb_ret));
		BOOT_STATUS("USB console failed: %s", esp_err_to_name(usb_ret));
	}
	if (usb_ret==ESP_OK) {
		esp_err_t dl_ret=tablet_devlink_init();
		if (dl_ret!=ESP_OK && dl_ret!=ESP_ERR_NOT_SUPPORTED) ESP_LOGW(TAG, "No development link (%s)", esp_err_to_name(dl_ret));
	}
	if (crashed) ESP_LOGE(TAG, "%s", crash_report);	//again, now on the USB console
	log_internal_heap("after LCD and USB init");

	BOOT_STATUS("Mounting SD card...");
	bool sd_ok=sdcard_mount_blkcache("/sdcard", 15);
	if (sd_ok) tablet_settings_load();
	tablet_settings_apply();		//backlight from the settings

	BOOT_STATUS("Starting battery, touch and button...");
	if (tablet_battery_init()==ESP_OK) ESP_LOGI(TAG, "Battery measurement running");
	ret=tablet_touch_init();
	if (ret!=ESP_OK) ESP_LOGW(TAG, "No touch input (%s)", esp_err_to_name(ret));
	tablet_button_init();
	log_internal_heap("before ScummVM");

	if (!sd_ok) {
		BOOT_ERROR("No SD card (or no FAT file system)\nScummVM needs the scummvm folder on the card");
		ESP_LOGE(TAG, "ScummVM needs an SD card with the scummvm folder, halted");
		return 0;
	}

	BOOT_STATUS("Starting ScummVM...");
	g_system = OSystem_esp32_create(false);
	assert(g_system);

	int stack_depth=512*1024;
	//The TCB must be in internal RAM (FreeRTOS checks it); the 512 KiB stack lives in PSRAM
	StaticTask_t *taskbuf=(StaticTask_t*)heap_caps_calloc(1, sizeof(StaticTask_t), MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
	uint8_t *stackbuf=(uint8_t*)heap_caps_calloc(stack_depth, 1, MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
	s_main_task=xTaskCreateStaticPinnedToCore(main_task, "main", stack_depth, NULL, 2, (StackType_t*)stackbuf, taskbuf, 0);
	return 0;
}

} //extern c