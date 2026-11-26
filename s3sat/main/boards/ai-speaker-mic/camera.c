// boards/ai-speaker-mic/camera.c - camera.h on the Waveshare board. esp32-camera on the LCD_CAM peripheral; the sensor's
// control channel (SCCB) rides our I2C bus (sccb_i2c_port 0, the new driver),
// the frame lands in PSRAM by DMA, the sensor encodes the JPEG itself.
#include "camera.h"

#include <stdio.h>
#include <string.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "audio.h"
#include "board.h"
#include "light.h"
#include "ui.h"
#include "wake.h"

static const char *TAG = "camera";
#define XCLK_HZ 10000000               // 20 MHz coupled into the shared I2C: a camera start failed 1 in 4
                                       // (register writes refused), 10 MHz 1 in 20 and plenty for SVGA JPEG
#define JPEG_QUALITY 12                // 0 best .. 63; 12 = good and a 800x600 frame of 40-70 KB
#define SETTLE_FRAMES 3                // the exposure finds the room over a few frames
#define WARN_MS 700                    // the ring blinks and two notes sound before the shot
#define TRIES 3                        // the shared bus still loses a register write now and then:
#define RETRY_MS 100                   // powered down and started again

static bool present, busy;
static volatile bool streaming;        // a stream holds the sensor up (camera_stream_start .. stop)
static camera_fb_t *stream_fb;         // the frame the stream's reader holds
static char sensor_name[16];
static uint16_t pid;
static SemaphoreHandle_t lock;

static const struct { int w, h; framesize_t size; } SIZES[] = {
    {640, 480, FRAMESIZE_VGA}, {800, 600, FRAMESIZE_SVGA}, {1024, 768, FRAMESIZE_XGA},
    {1280, 1024, FRAMESIZE_SXGA}, {1600, 1200, FRAMESIZE_UXGA}, {2560, 1920, FRAMESIZE_QSXGA},
};
#define DEFAULT_SIZE 1                 // 800x600

static int largest(void) { return pid == OV5640_PID ? 5 : 4; }   // an OV2640 or OV3660 tops out at 1600x1200 here

// `frames` 1 = a shot: one buffer, filled when asked. 2 = a stream: the driver keeps filling and hands over the newest.
static camera_config_t config(framesize_t size, int quality, int frames)
{
    camera_config_t c = {
        .pin_pwdn = -1, .pin_reset = -1,                          // both are on the expander (board.c)
        .pin_xclk = BOARD_CAM_XCLK,
        .pin_sccb_sda = -1, .pin_sccb_scl = -1, .sccb_i2c_port = 0,   // the shared bus, already up
        .pin_d7 = BOARD_CAM_D7, .pin_d6 = BOARD_CAM_D6, .pin_d5 = BOARD_CAM_D5, .pin_d4 = BOARD_CAM_D4,
        .pin_d3 = BOARD_CAM_D3, .pin_d2 = BOARD_CAM_D2, .pin_d1 = BOARD_CAM_D1, .pin_d0 = BOARD_CAM_D0,
        .pin_vsync = BOARD_CAM_VSYNC, .pin_href = BOARD_CAM_HREF, .pin_pclk = BOARD_CAM_PCLK,
        .xclk_freq_hz = XCLK_HZ, .ledc_timer = LEDC_TIMER_1, .ledc_channel = LEDC_CHANNEL_1,   // timer 0 is the backlight
        .pixel_format = PIXFORMAT_JPEG, .frame_size = size, .jpeg_quality = quality,
        .fb_count = frames, .fb_location = CAMERA_FB_IN_PSRAM, .grab_mode = frames > 1 ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY,
    };
    return c;
}

static bool up(framesize_t size, int quality, int frames, char *why, size_t why_len)
{
    board_camera_power(true);
    vTaskDelay(pdMS_TO_TICKS(30));
    // Frames go straight into the PSRAM buffer by DMA. The driver's other way
    // wants 16 KB of internal RAM in one piece at every shot, and a board that
    // has run for a while has 13 (2026-10-08: "the camera did not start").
    esp_camera_set_psram_mode(true);
    camera_config_t c = config(size, quality, frames);
    esp_err_t err = esp_camera_init(&c);
    if (err != ESP_OK) {
        board_camera_power(false);
        if (why) snprintf(why, why_len, "the camera did not start (%s)", esp_err_to_name(err));
        return false;
    }
    return true;
}

static void down(void)
{
    esp_camera_deinit();
    board_camera_power(false);
}

void camera_start(void)
{
    lock = xSemaphoreCreateMutex();
    char why[80] = {0};
    if (!up(FRAMESIZE_VGA, JPEG_QUALITY, 1, why, sizeof why)) { ESP_LOGI(TAG, "no camera on the plug (%s)", why); return; }
    sensor_t *s = esp_camera_sensor_get();
    camera_sensor_info_t *info = s ? esp_camera_sensor_get_info(&s->id) : NULL;
    pid = s ? s->id.PID : 0;
    strlcpy(sensor_name, info && info->name ? info->name : "camera", sizeof sensor_name);
    present = true;
    down();
    ESP_LOGI(TAG, "%s on the plug (pid 0x%x): powered down until a shot", sensor_name, pid);
}

bool camera_present(void) { return present; }
const char *camera_sensor_name(void) { return sensor_name; }
bool camera_busy(void) { return busy; }

cJSON *camera_sizes(void)
{
    cJSON *a = cJSON_CreateArray();
    char text[16];
    for (int i = 0; present && i <= largest(); i++) {
        snprintf(text, sizeof text, "%dx%d", SIZES[i].w, SIZES[i].h);
        cJSON_AddItemToArray(a, cJSON_CreateString(text));
    }
    return a;
}

// One try: up, the exposure settles, one frame copied out, down.
static bool shoot(int pick, snap_t *out, char *why, size_t why_len)
{
    if (!up(SIZES[pick].size, JPEG_QUALITY, 1, why, why_len)) return false;
    bool ok = false;
    camera_fb_t *fb;
    for (int n = 0; n < SETTLE_FRAMES; n++) {
        fb = esp_camera_fb_get();
        if (!fb) break;                           // a stream that gives nothing now gives nothing: the next try, not 4 s more each
        esp_camera_fb_return(fb);
    }
    fb = fb ? esp_camera_fb_get() : NULL;
    if (fb && fb->len > 4) {
        out->jpeg = heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM);
        if (out->jpeg) {
            memcpy(out->jpeg, fb->buf, fb->len);
            out->len = fb->len; out->w = fb->width; out->h = fb->height;
            ok = true;
        } else strlcpy(why, "no memory for the picture", why_len);
    } else strlcpy(why, "the camera gave no frame", why_len);
    if (fb) esp_camera_fb_return(fb);
    down();
    return ok;
}

bool camera_snap(int w, int h, bool flash, snap_t *out, char *why, size_t why_len)   // no light beside this lens: `flash` asks nothing
{
    memset(out, 0, sizeof *out);
    if (!present) { strlcpy(why, "this board has no camera", why_len); return false; }
    if (!lock || xSemaphoreTake(lock, 0) != pdTRUE) { strlcpy(why, streaming ? "the camera is streaming" : "a picture is already being taken", why_len); return false; }
    busy = true;
    int pick = DEFAULT_SIZE;
    for (int i = 0; i <= largest(); i++) if (SIZES[i].w == w && SIZES[i].h == h) pick = i;
    // the room is warned first, as the Pi does: white blinks and two notes
    light_cue("camera");
    audio_tone(880, 120);
    vTaskDelay(pdMS_TO_TICKS(60));
    audio_tone(1320, 160);
    vTaskDelay(pdMS_TO_TICKS(WARN_MS));
    bool ok = false;
    for (int n = 0; n < TRIES && !ok; n++) {
        if (n) {
            ESP_LOGW(TAG, "try %d of %d: %s", n + 1, TRIES, why);
            vTaskDelay(pdMS_TO_TICKS(RETRY_MS));
        }
        ok = shoot(pick, out, why, why_len);
    }
    light_camera_done();                            // back to the brain's cue, or idle
    busy = false;
    xSemaphoreGive(lock);
    if (ok) ESP_LOGI(TAG, "snap %dx%d, %u bytes", out->w, out->h, (unsigned)out->len);
    else ESP_LOGW(TAG, "no snap: %s", why);
    return ok;
}

void camera_snap_done(snap_t *s)
{
    free(s->jpeg);
    s->jpeg = NULL;
    s->len = 0;
}

// --- a stream (camera.h): the sensor up for as long as one reader takes frames ------------------
// Two buffers and the newest frame, so a slow reader gets the present, not a queue of the past.
// The lock is the shot's: taken at the start, given at the stop, by the one task that streams.
#define STREAM_SIZE 0                  // 640x480 unless asked
#define STREAM_QUALITY 12              // as a shot; a higher number is a smaller, rougher frame

// The stream's side mode (Krem, 2026-11-26). The speaker rides the car on its own battery and a stream is all it is
// asked for meanwhile, so for as long as one runs what a stream does not need is put down:
//   the wake word and the mic's front end (nothing is fed, so nothing listens: no question, no /audio/listen),
//   the ring (dark: the two notes at the start are the sign), the glass (backlight off), the touch chip (not read).
// Each by a flag of its own beside the person's switch, never the switch itself, so leaving puts back exactly what
// was there: a ring or a wake word that was OFF before the stream is off after it. Nothing here runs unless a stream does.
// Left running on purpose: the amplifier and the codec (her voice still plays, and the clock they share with the mic
// is not touched), the link to Sapphire, LVGL's own housekeeping behind the dark glass.
static bool side_on, ear_was_off;

static void side_mode(bool on)
{
    if (on == side_on) return;
    side_on = on;
    if (on) ear_was_off = audio_suspended();       // the bench's `ear=off`: then it is not ours to give back
    wake_quiet(on);
    if (!ear_was_off) audio_suspend(on);
    light_camera_stream(on);
    ui_quiet(on);
    ESP_LOGI(TAG, "%s", on ? "side mode: wake word, mic, ring, glass and touch put down for the stream" : "side mode over: all as before the stream");
}

bool camera_can_stream(void) { return present; }
bool camera_streaming(void) { return streaming; }

bool camera_stream_start(int w, int h, int quality, char *why, size_t why_len)
{
    if (!present) { strlcpy(why, "this board has no camera", why_len); return false; }
    if (wake_busy()) { strlcpy(why, "a question is being heard or sent: try again in a moment", why_len); return false; }   // the mic is about to be put down
    if (!lock || xSemaphoreTake(lock, 0) != pdTRUE) { strlcpy(why, streaming ? "the camera is already streaming" : "a picture is being taken", why_len); return false; }
    busy = true;
    int pick = STREAM_SIZE;
    for (int i = 0; i <= largest(); i++) if (SIZES[i].w == w && SIZES[i].h == h) pick = i;
    if (quality < 4 || quality > 63) quality = STREAM_QUALITY;
    audio_tone(880, 120);                           // the room is told before the sensor has power
    vTaskDelay(pdMS_TO_TICKS(60));
    audio_tone(1320, 160);
    side_mode(true);
    bool ok = false;
    for (int n = 0; n < TRIES && !ok; n++) {
        if (n) {
            ESP_LOGW(TAG, "stream, try %d of %d: %s", n + 1, TRIES, why);
            vTaskDelay(pdMS_TO_TICKS(RETRY_MS));
        }
        ok = up(SIZES[pick].size, quality, 2, why, why_len);
        if (ok) {                                   // a sensor that started but gives nothing is started again, as for a shot
            camera_fb_t *fb = esp_camera_fb_get();
            if (fb) esp_camera_fb_return(fb);
            else { down(); strlcpy(why, "the camera gave no frame", why_len); ok = false; }
        }
    }
    if (!ok) {
        side_mode(false);
        busy = false;
        xSemaphoreGive(lock);
        ESP_LOGW(TAG, "no stream: %s", why);
        return false;
    }
    streaming = true;
    ESP_LOGI(TAG, "streaming %dx%d, quality %d", SIZES[pick].w, SIZES[pick].h, quality);
    return true;
}

const uint8_t *camera_stream_frame(size_t *len)
{
    camera_stream_frame_done();
    if (!streaming) return NULL;
    stream_fb = esp_camera_fb_get();                // waits for the next whole frame (the driver gives up after 4 s)
    if (!stream_fb) return NULL;
    if (stream_fb->len < 4) { camera_stream_frame_done(); return NULL; }
    *len = stream_fb->len;
    return stream_fb->buf;
}

void camera_stream_frame_done(void)
{
    if (stream_fb) esp_camera_fb_return(stream_fb);
    stream_fb = NULL;
}

void camera_stream_stop(void)
{
    if (!streaming) return;
    camera_stream_frame_done();
    down();
    streaming = false;
    side_mode(false);
    busy = false;
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "stream ended: the sensor is powered down");
}

// --- the shared API's rest (camera.h): this board's sensor makes its own JPEG and is powered down
// after every shot (Krem, 2026-10-07: the sensor is physically off), so there is no warm sensor to
// put to sleep, no encoder to time, and none of the pendant's bench knobs. ---------------------------
bool camera_has_flash(void) { return false; }
void camera_sleep(void) {}
int camera_last_encode_ms(void) { return 0; }
bool camera_set_format(const char *name) { return false; }
const char *camera_format(void) { return "jpeg"; }
bool camera_set_dma(const char *name) { return false; }
const char *camera_dma(void) { return "psram"; }
void camera_set_xclk(int hz) {}

