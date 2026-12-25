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


#include "common/config-manager.h"
#include "common/str.h"
#include "common/textconsole.h"	// for warning() & error()
#include "common/translation.h"
#include "engines/engine.h"
#include "graphics/blit.h"
#include "gui/ThemeEngine.h"
#include "esp-graphics.h"
#include "tablet_lcd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "common/memstream.h"
#include "image/image_decoder.h"
#include "image/png.h"

#define TAG "EspGraphics"

//Present statistics and tuning for the development link (tablet_devlink.c "gfx")
static volatile int s_present_fps=30;
//experiments: 1 = skip the CLUT conversion, 2 = skip the PPA (no present), 4 = skip the surface copy
static volatile int s_gfx_skip=0;
extern "C" void tablet_gfx_set_skip(int mask) { s_gfx_skip=mask; }
static struct {
	uint32_t presents, dirty_px, conv_us, conv_max, ppa_us, ppa_max, copy_us;
	int w, h;
} s_gst;

extern "C" void tablet_gfx_set_fps(int fps) {
	if (fps>=1 && fps<=60) s_present_fps=fps;
}

extern "C" int tablet_gfx_stats(char *buf, size_t len, bool reset) {
	int n=snprintf(buf, len, "fps_cap=%d presents=%u size=%dx%d dirty_px=%u conv_us=%u (max %u) ppa_us=%u (max %u) copy_us=%u",
		s_present_fps, (unsigned)s_gst.presents, s_gst.w, s_gst.h, (unsigned)s_gst.dirty_px,
		(unsigned)s_gst.conv_us, (unsigned)s_gst.conv_max, (unsigned)s_gst.ppa_us, (unsigned)s_gst.ppa_max, (unsigned)s_gst.copy_us);
	if (reset) {
		int w=s_gst.w, h=s_gst.h;
		memset(&s_gst, 0, sizeof(s_gst));
		s_gst.w=w; s_gst.h=h;
	}
	return n;
}

//The panel is 720x1280; everything here is landscape, tablet_lcd rotates it. The GUI overlay has
//its own (smaller) size, the PPA stretches it to the screen (CONFIG_TABLET_GUI_RES).
#define SCREEN_WIDTH    CONFIG_TABLET_GUI_W
#define SCREEN_HEIGHT   CONFIG_TABLET_GUI_H
//PPA output buffers must be a multiple of the 128 byte cache line
#define OVERLAY_BYTES   ((SCREEN_WIDTH*SCREEN_HEIGHT*2+127)&~127)

extern const uint8_t loading_png_start[] asm("_binary_loading_png_start");
extern const uint8_t loading_png_end[] asm("_binary_loading_png_end");

static const Graphics::PixelFormat kRgb565(2, 5, 6, 5, 0, 11, 5, 0, 0);

bool EspGraphicsManager::hasFeature(OSystem::Feature f) const {
	if (f==OSystem::kFeatureTouchscreen) return true;
	if (f==OSystem::kFeatureNoQuit) return true;
	if (f==OSystem::kFeatureStretchMode) return true;
	if (f==OSystem::kFeatureVirtualKeyboard) return true;
	if (f==OSystem::kFeatureAspectRatioCorrection) return true;
	return false;
}

void EspGraphicsManager::setFeatureState(OSystem::Feature f, bool enable) {
	if (f==OSystem::kFeatureAspectRatioCorrection && tablet_lcd_get_aspect()!=enable) {
		tablet_lcd_set_aspect(enable);
		//show the current picture again with the new geometry
		if (_surf[_cur_fb].w>0) _dirty[_cur_fb]=Common::Rect(0, 0, _surf[_cur_fb].w, _surf[_cur_fb].h);
		_overlayDirty=true;
	}
}

//"fit": aspect ratio kept, black bars (default); "stretch": whole screen (on-board menu: full screen)
static const OSystem::GraphicsMode s_stretchModes[] = {
	{"fit", "Fit to screen", 0},
	{"stretch", "Stretch to screen", 1},
	{nullptr, nullptr, 0}
};

const OSystem::GraphicsMode *EspGraphicsManager::getSupportedStretchModes() const {
	return s_stretchModes;
}

bool EspGraphicsManager::setStretchMode(int mode) {
	if (mode!=0 && mode!=1) return false;
	if (tablet_lcd_get_stretch()!=(mode==1)) {
		tablet_lcd_set_stretch(mode==1);
		if (_surf[_cur_fb].w>0) _dirty[_cur_fb]=Common::Rect(0, 0, _surf[_cur_fb].w, _surf[_cur_fb].h);
		_overlayDirty=true;
	}
	return true;
}

int EspGraphicsManager::getStretchMode() const {
	return tablet_lcd_get_stretch() ? 1 : 0;
}

bool EspGraphicsManager::getFeatureState(OSystem::Feature f) const {
	if (f==OSystem::kFeatureAspectRatioCorrection) return tablet_lcd_get_aspect();
	return false;
}


void EspGraphicsManager::gfxTaskStub(void *param) {
	EspGraphicsManager *obj=(EspGraphicsManager*)param;
	obj->gfxTask();
}

//Returns the picture of surface fbno as packed RGB565. CLUT8 and other formats are converted into
//buf (reallocated if the size changed; dirtyOnly converts only the dirty rectangle), RGB565
//surfaces are returned as they are.
const uint16_t *EspGraphicsManager::toRgb565(int fbno, uint16_t *&buf, int &bufSize, bool dirtyOnly) {
	Graphics::Surface &surf=_surf[fbno];
	if (surf.format==kRgb565 && surf.pitch==surf.w*2) return (const uint16_t*)surf.getPixels();
	int need=surf.w*surf.h;
	Common::Rect r=_dirty[fbno];
	if (need!=bufSize || !buf) {
		free(buf);
		buf=(uint16_t*)heap_caps_calloc(need, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
		bufSize=buf?need:0;
		dirtyOnly=false;
		if (!buf) return nullptr;
	}
	if (!dirtyOnly) r=Common::Rect(0, 0, surf.w, surf.h);
	r.clip(Common::Rect(0, 0, surf.w, surf.h));
	if (surf.format.bytesPerPixel==1) {
		uint16_t pal16[256];
		for (int i=0; i<256; i++) {
			int cr=_pal[fbno][i*3+0];
			int cg=_pal[fbno][i*3+1];
			int cb=_pal[fbno][i*3+2];
			pal16[i]=((cr>>3)<<11)|((cg>>2)<<5)|(cb>>3);
		}
		for (int y=r.top; y<r.bottom; y++) {
			const uint8_t *src=(const uint8_t*)surf.getBasePtr(r.left, y);
			uint16_t *dst=&buf[surf.w*y+r.left];
			for (int x=r.left; x<r.right; x++) *dst++=pal16[*src++];
		}
	} else {
		//Generic (slow) path for the other RGB formats
		for (int y=r.top; y<r.bottom; y++) {
			uint16_t *dst=&buf[surf.w*y+r.left];
			for (int x=r.left; x<r.right; x++) {
				uint8_t cr, cg, cb;
				surf.format.colorToRGB(surf.getPixel(x, y), cr, cg, cb);
				*dst++=((cr>>3)<<11)|((cg>>2)<<5)|(cb>>3);
			}
		}
	}
	return buf;
}

void EspGraphicsManager::gfxTask() {
	uint16_t *rgbfb=NULL;
	int rgbfb_size=0;

	while(1) {
		int fbno=0;
		if (xQueueReceive(_fb_num_q, (void*)(&fbno), portMAX_DELAY)) {
			if (fbno==-1) {
				tablet_lcd_present((const uint16_t*)_overlay.getPixels(), SCREEN_WIDTH, SCREEN_HEIGHT);
			} else if (_surf[fbno].w>0 && _surf[fbno].h>0) {
				int64_t t0=esp_timer_get_time();
				const uint16_t *pic=(s_gfx_skip&1) && rgbfb ? rgbfb : toRgb565(fbno, rgbfb, rgbfb_size, true);
				int64_t t1=esp_timer_get_time();
				//Dropped (ESP_ERR_INVALID_STATE) while the on-board menu is shown
				if (pic && !(s_gfx_skip&2)) tablet_lcd_present_rows(pic, _surf[fbno].w, _surf[fbno].h, _dirty[fbno].top, _dirty[fbno].bottom);
				int64_t t2=esp_timer_get_time();
				s_gst.presents++;
				s_gst.w=_surf[fbno].w; s_gst.h=_surf[fbno].h;
				s_gst.dirty_px+=_dirty[fbno].width()*_dirty[fbno].height();
				s_gst.conv_us+=t1-t0; if (t1-t0>s_gst.conv_max) s_gst.conv_max=t1-t0;
				s_gst.ppa_us+=t2-t1; if (t2-t1>s_gst.ppa_max) s_gst.ppa_max=t2-t1;
			}
			xQueueSend(_fb_ret_q, &fbno, portMAX_DELAY);
		}
	}
}



void EspGraphicsManager::init() {
	//The overlay goes through the PPA (as input, and as output of tablet_lcd_scale_to): cache line aligned
	void *ovl=heap_caps_aligned_calloc(128, 1, OVERLAY_BYTES, MALLOC_CAP_SPIRAM);
	ESP_LOGI(TAG, "GUI overlay %dx%d, stretched to %dx%d", SCREEN_WIDTH, SCREEN_HEIGHT, TABLET_W, TABLET_H);
	assert(ovl);
	_overlay.init(SCREEN_WIDTH, SCREEN_HEIGHT, SCREEN_WIDTH*sizeof(uint16_t), ovl, getOverlayFormat());

	//Show 'Loading...' image
	Image::PNGDecoder d;
	Common::MemoryReadStream str=Common::MemoryReadStream(loading_png_start, loading_png_end-loading_png_start);
	if (d.loadStream(str)) {
		const Graphics::Surface *s=d.getSurface();
		uint16_t *ob=(uint16_t*)ovl;
		for (int y=0; y<s->h && y<SCREEN_HEIGHT; y++) {
			uint16_t *q=&ob[SCREEN_WIDTH*((SCREEN_HEIGHT-s->h)/2+y)+(SCREEN_WIDTH-s->w)/2];
			for (int x=0; x<s->w && x<SCREEN_WIDTH; x++) {
				uint8_t r, g, b;
				s->format.colorToRGB(s->getPixel(x, y), r, g, b);
				*q++=((r>>3)<<11)|((g>>2)<<5)|(b>>3);
			}
		}
	}
	tablet_lcd_present((const uint16_t*)ovl, SCREEN_WIDTH, SCREEN_HEIGHT);

	_cur_fb=0;
	_fb_num_q=xQueueCreate(1, sizeof(int));
	_fb_ret_q=xQueueCreate(1, sizeof(int));

	int fbno=1;
	xQueueSend(_fb_ret_q, &fbno, portMAX_DELAY);
	//Core 0: the PPA calls esp_cache_msync() on every frame, which runs with interrupts disabled on
	//the calling core. Core 1 is left to the LCD bounce buffer interrupts (tablet_lcd_init).
	xTaskCreatePinnedToCore(gfxTaskStub, "gfx", 6144, (void*)this, 6, NULL, 0);
}


void EspGraphicsManager::initSize(uint width, uint height, const Graphics::PixelFormat *format) {
	ESP_LOGI(TAG, "EspGraphicsManager::initSize %d %d", width, height);

	int fbno;
	//Wait until current frame is processed before we change things
	xQueueReceive(_fb_ret_q, (void*)(&fbno), portMAX_DELAY);
	xQueueSend(_fb_ret_q, &fbno, portMAX_DELAY);
	//Gfx task should be idle now.

	_width = width;
	_height = height;
	_format = format ? *format : Graphics::PixelFormat::createFormatCLUT8();
	_prevValid=false;
	for (int i=0; i<2; i++) {
		_surf[i].free();
		_surf[i].create(width, height, _format);
		_dirty[i]=Common::Rect(0, 0, width, height);
	}

}

Graphics::Surface *EspGraphicsManager::lockScreen() {
	return &_surf[_cur_fb];
}

void EspGraphicsManager::unlockScreen() {
	_dirty[_cur_fb]=Common::Rect(0,0,_surf[_cur_fb].w, _surf[_cur_fb].h);
}

void EspGraphicsManager::updateScreen() {
	//Nothing changed: skip the frame (saves a PPA pass and PSRAM bandwidth the LCD needs)
	if (_overlayVisible) {
		if (!_overlayDirty && _lastShownOverlay) return;
	} else {
		if (_dirty[_cur_fb].isEmpty() && !_lastShownOverlay) return;
	}

	//limit to 30fps
	if ((esp_timer_get_time()-_last_time_updated)<(1000000/s_present_fps)) return;
	//Many engines redraw the whole screen every frame with the same picture: present only the
	//rows that really changed, nothing if none did (every PPA pass loads PSRAM, see refineDirty)
	if (!_overlayVisible && !_lastShownOverlay && !refineDirty()) return;
	_last_time_updated=esp_timer_get_time();
	if (_overlayVisible) _overlayDirty=false;
	//back from the overlay: the whole game picture
	if (!_overlayVisible && _lastShownOverlay) _dirty[_cur_fb]=Common::Rect(0, 0, _surf[_cur_fb].w, _surf[_cur_fb].h);
	_lastShownOverlay=_overlayVisible;

	uint64_t t=esp_timer_get_time();

	int fbno;
	if (_overlayVisible) {
		fbno=-1;
	} else {
		fbno=_cur_fb;
		if (fbno==0) _cur_fb=1; else _cur_fb=0;
	}

	xQueueSend(_fb_num_q, &fbno, portMAX_DELAY);
	//wait until the other one is done
	int ret_fbno;
	xQueueReceive(_fb_ret_q, (void*)(&ret_fbno), portMAX_DELAY);
	if (fbno!=-1 && ret_fbno!=_cur_fb) {
		ESP_LOGW(TAG, "Huh, fbno != ret_fbno");
	}
	if (!_overlayVisible) {
		//use fb we're going to display as base of fb we're going to modify next
		int64_t tc=esp_timer_get_time();
		//the new surface holds the picture before this one: only the changed rows differ
		const Common::Rect &d=_dirty[fbno];
		int pitch=_surf[fbno].pitch;
		if (!(s_gfx_skip&4) && d.bottom>d.top)
			memcpy((byte*)_surf[_cur_fb].getPixels()+d.top*pitch, (const byte*)_surf[fbno].getPixels()+d.top*pitch, (d.bottom-d.top)*pitch);
		memcpy(_pal[_cur_fb], _pal[fbno], 256*3);
		_prevValid=true;
		s_gst.copy_us+=esp_timer_get_time()-tc;
		_dirty[_cur_fb]=Common::Rect(0, 0, 0, 0);
	}
	t=esp_timer_get_time()-t;
	if (t>33000) {
		//at most one warning every 5 s, the console must not slow things down further
		_slowCount++;
		int64_t now=esp_timer_get_time();
		if (now-_slowWarnTime>5000000) {
			ESP_LOGW(TAG, "updateScreen took %d us (%d slow frames in the last 5 s)", (int)t, _slowCount);
			_slowWarnTime=now;
			_slowCount=0;
		}
	}
}

//Shrinks the dirty rectangle of the current surface to the rows that differ from the picture last
//presented (the other surface). False if nothing changed. With a new palette everything changed.
bool EspGraphicsManager::refineDirty() {
	Common::Rect &d=_dirty[_cur_fb];
	if (d.isEmpty()) return false;
	if (!_prevValid || (s_gfx_skip&8)) return true;
	int prev=_cur_fb^1;
	const Graphics::Surface &a=_surf[_cur_fb], &b=_surf[prev];
	if (a.w!=b.w || a.h!=b.h || a.format!=b.format) return true;
	if (a.format.bytesPerPixel==1 && memcmp(_pal[_cur_fb], _pal[prev], sizeof(_pal[0]))) return true;
	int bpp=a.format.bytesPerPixel;
	int left=CLIP<int>(d.left, 0, a.w), right=CLIP<int>(d.right, 0, a.w);
	int top=CLIP<int>(d.top, 0, a.h), bottom=CLIP<int>(d.bottom, 0, a.h);
	size_t n=(right-left)*bpp;
	if (n==0) { d=Common::Rect(0, 0, 0, 0); return false; }
	while (top<bottom && !memcmp(a.getBasePtr(left, top), b.getBasePtr(left, top), n)) top++;
	while (bottom>top && !memcmp(a.getBasePtr(left, bottom-1), b.getBasePtr(left, bottom-1), n)) bottom--;
	if (top>=bottom) { d=Common::Rect(0, 0, 0, 0); return false; }
	d.top=top;
	d.bottom=bottom;
	return true;
}

void EspGraphicsManager::copyRectToScreen(const void *buf, int pitch, int x, int y, int w, int h) {
	_surf[_cur_fb].copyRectToSurface(buf, pitch, x, y, w, h);
	if (_dirty[_cur_fb].top==_dirty[_cur_fb].bottom) {
		_dirty[_cur_fb].top=y;
		_dirty[_cur_fb].bottom=y+h;
		_dirty[_cur_fb].left=x;
		_dirty[_cur_fb].right=x+w;
	} else {
		if (_dirty[_cur_fb].top>y) _dirty[_cur_fb].top=y;
		if (_dirty[_cur_fb].bottom<y+h) _dirty[_cur_fb].bottom=y+h;
		if (_dirty[_cur_fb].left>x) _dirty[_cur_fb].left=x;
		if (_dirty[_cur_fb].right<x+w) _dirty[_cur_fb].right=x+w;
	}
}

void EspGraphicsManager::beginGFXTransaction() {
}

OSystem::TransactionError EspGraphicsManager::endGFXTransaction() {
	return OSystem::kTransactionSuccess;
}

void EspGraphicsManager::setPalette(const byte *colors, uint start, uint num) {
	int p=start*3;
	for (int i=0; i<num*3; i++) {
		if (p < 3*256) {
			_pal[_cur_fb][p++]=colors[i];
		}
	}
	//we need to recalculate the 16bit rgb surface.
	_dirty[_cur_fb]=Common::Rect(0,0,_surf[_cur_fb].w, _surf[_cur_fb].h);
}

void EspGraphicsManager::grabPalette(byte *colors, uint start, uint num) const {
	for (int i=0; i<num*3; i++) {
		colors[i]=_pal[_cur_fb][start*3+i];
	}
}

void EspGraphicsManager::copyRectToOverlay(const void *buf, int pitch, int x, int y, int w, int h) {
	_overlay.copyRectToSurface(buf, pitch, x, y, w, h);
	_overlayDirty=true;
}

void EspGraphicsManager::grabOverlay(Graphics::Surface &surface) const {
	surface.copyFrom(_overlay);
}

int16 EspGraphicsManager::getOverlayHeight() const {
	return SCREEN_HEIGHT;
}

int16 EspGraphicsManager::getOverlayWidth() const {
	return SCREEN_WIDTH;
}

void EspGraphicsManager::clearOverlay() {
	_overlayDirty=true;
	//The overlay starts out as the current game picture, scaled like on screen
	if (_surf[_cur_fb].w>0 && _surf[_cur_fb].h>0) {
		const uint16_t *pic=toRgb565(_cur_fb, _clearBuf, _clearBufSize, false);
		if (pic && tablet_lcd_scale_to(pic, _surf[_cur_fb].w, _surf[_cur_fb].h,
				(uint16_t*)_overlay.getPixels(), SCREEN_WIDTH, SCREEN_HEIGHT, OVERLAY_BYTES)==ESP_OK) return;
	}
	memset(_overlay.getPixels(), 0, SCREEN_WIDTH*SCREEN_HEIGHT*sizeof(uint16_t));
}

int EspGraphicsManager::getTouch(Common::Point &pos) {
	uint16_t x[3], y[3];
	int num=tablet_touch_get(x, y, 3);
	if (num!=0) {
		//touch is in screen (1280x720) coordinates: map it back into the overlay or the game
		int w=_width, h=_height;
		if (_overlayVisible || w==0 || h==0) {
			w=SCREEN_WIDTH;
			h=SCREEN_HEIGHT;
		}
		int ox, oy, ow, oh;
		tablet_lcd_viewport(w, h, &ox, &oy, &ow, &oh);
		int gx=((int)x[0]-ox)*w/ow;
		int gy=((int)y[0]-oy)*h/oh;
		pos.x=CLIP(gx, 0, w-1);
		pos.y=CLIP(gy, 0, h-1);
	}
	return num;
}
