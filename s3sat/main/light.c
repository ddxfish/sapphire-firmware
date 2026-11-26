// light.c - see light.h. 25 frames a second on its own small task, on the board's lights
// (board.h: the speaker's ring of seven, the pendant's one RGB LED on its expander, where a
// spin is a pulse and a rainbow is the hue going round).
#include "light.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "audio.h"
#include "board.h"
#include "capture.h"
#include "settings.h"
#include "wake.h"

#define FPS 25
#define ERROR_FRAMES 36                // three red blinks

static const struct { const char *name; uint8_t r, g, b; } COLORS[] = {
    {"sapphire", 90, 140, 220}, {"red", 255, 0, 0}, {"green", 0, 255, 0}, {"blue", 0, 0, 255},
    {"cyan", 0, 255, 255}, {"magenta", 255, 0, 255}, {"yellow", 255, 200, 0}, {"orange", 255, 100, 0},
    {"amber", 255, 140, 0}, {"pink", 255, 80, 140}, {"purple", 140, 0, 255}, {"teal", 0, 160, 140},
    {"lime", 160, 255, 0}, {"white", 255, 255, 255}, {"warm", 255, 180, 110}, {"off", 0, 0, 0},
};
static const char *PATTERNS[PAT_COUNT] = {"solid", "pulse", "blink", "heartbeat", "spin", "rainbow"};
static const char *PATTERN_HELP[PAT_COUNT] = {
    "no motion", "slowly brighter and dimmer", "on and off", "two quick beats, then rest",
    "one light going round", "colors going round",
};

static bool have;                                  // board_leds_start: there is a light
static SemaphoreHandle_t lock;
static look_t looks[LOOK_COUNT];
static int hours_from = 8 * 60, hours_until = 0;   // minutes of the day; equal = always on. Built in: dark 00:00-08:00
static look_t held;                                // what she set
static int64_t held_until_us;                      // 0 = not held; -1 = until cleared
static bool dark;                                  // off: dark until cleared, through every state and every restart (settings.ring_off)
static bool backing;                               // a backup is landing on the card
static char cue[16] = "starting";
static volatile bool streaming;                    // the camera streams in its side mode: the ring is dark over everything (light_camera_stream)
static int error_left;
static int frame;

// what "set" starts from: plainly visible, so "pink" means pink
const look_t LIGHT_PLAIN = {90, 140, 220, false, PAT_SOLID, 60, 0.02f, 0.5f, true};

static const look_t DEFAULTS[LOOK_COUNT] = {
    {90, 140, 220, false, PAT_HEARTBEAT, 33, 0.02f, 0.10f, true},     // resting
    {255, 200, 0, false, PAT_SPIN, 60, 0.02f, 0.45f, true},           // listening
    {0, 0, 0, true, PAT_SPIN, 60, 0.02f, 0.45f, true},                // thinking: rainbow spin
    {140, 0, 255, false, PAT_PULSE, 40, 0.02f, 0.45f, true},          // tool: purple pulse
    {0, 255, 255, false, PAT_SOLID, 30, 0.02f, 0.35f, true},          // speaking: cyan
    {255, 0, 0, false, PAT_PULSE, 30, 0.02f, 0.30f, true},            // no link
    {0, 0, 0, false, PAT_PULSE, 20, 0.0f, 0.10f, true},               // night: off; a color here shows softly
};

const char *LIGHT_SLOTS[LOOK_COUNT] = {"resting", "listening", "thinking", "tool", "speaking", "nolink", "night"};

// a look with no color at all: "off" as a look. Painted as nothing.
static bool black(const look_t *l) { return !l || !l->set || (!l->rainbow && !l->r && !l->g && !l->b); }

// --- colors ------------------------------------------------------------------------

static void hsv(float h, float level, uint8_t *r, uint8_t *g, uint8_t *b)
{
    h = h - floorf(h);
    float x = h * 6, f = x - floorf(x);
    int i = (int)x % 6;
    float p = 0, q = 1 - f, t = f;
    float rr = i == 0 ? 1 : i == 1 ? q : i == 2 ? p : i == 3 ? p : i == 4 ? t : 1;
    float gg = i == 0 ? t : i == 1 ? 1 : i == 2 ? 1 : i == 3 ? q : i == 4 ? p : p;
    float bb = i == 0 ? p : i == 1 ? p : i == 2 ? t : i == 3 ? 1 : i == 4 ? 1 : q;
    *r = (uint8_t)(rr * level * 255); *g = (uint8_t)(gg * level * 255); *b = (uint8_t)(bb * level * 255);
}

static const char *color_name(const look_t *l)
{
    if (l->rainbow) return "rainbow";
    for (size_t i = 0; i < sizeof COLORS / sizeof COLORS[0]; i++)
        if (COLORS[i].r == l->r && COLORS[i].g == l->g && COLORS[i].b == l->b) return COLORS[i].name;
    return NULL;
}

// --- drawing -----------------------------------------------------------------------

// Time is a double all the way to the beat's own fraction: as a float counted
// from boot it lost its small steps with the weeks, and by the third month the
// spinner stood still and a blink could come out solid (scout, 2026-10-11).
static float wave(double t, int bpm, pattern_t p)
{
    double beats = t * bpm / 60.0;             // beats since start
    float ph = (float)(beats - floor(beats)), beat = ph;   // sin is the same one beat on
    switch (p) {
    case PAT_PULSE: return 0.5f + 0.5f * sinf(2 * M_PI * beat);
    case PAT_BLINK: return ph < 0.5f ? 1 : 0;
    case PAT_HEARTBEAT: return ph < 0.12f ? 1 : ph < 0.25f ? 0.15f : ph < 0.37f ? 0.8f : 0;
    default: return 1;
    }
}

static uint8_t shown[3];               // the frame's average color: the glass mirrors the ring

static float part(double x) { return (float)(x - floor(x)); }

// One frame of the look on every light (BOARD_LEDS: a ring, or the pendant's one). A spin goes
// round a ring; one light cannot go round, so there it breathes. The frame's average is what the
// glass mirrors; the lights carry settings.ring, their own brightness.
static void draw_look(const look_t *l, double t)
{
    unsigned sum_r = 0, sum_g = 0, sum_b = 0;
    double turn = t * l->bpm / 60.0;
    int ring = settings.ring;
    for (int i = 0; i < BOARD_LEDS; i++) {
        float level, hue, at = (float)i / BOARD_LEDS;
        if (l->pattern == PAT_SPIN && BOARD_LEDS > 1) {
            float d = fmodf(i - part(turn) * BOARD_LEDS + BOARD_LEDS, BOARD_LEDS);   // distance behind the lead
            level = d < 1 ? 1 : d < 2 ? 0.35f : d < 3 ? 0.12f : 0;
            hue = at + part(turn * 0.1);
        } else if (l->pattern == PAT_SPIN) {
            level = wave(t, l->bpm, PAT_PULSE);
            hue = part(turn * 0.1);
        } else if (l->pattern == PAT_RAINBOW) {
            level = 1;
            hue = at + part(turn / 4);
        } else {
            level = wave(t, l->bpm, l->pattern);
            hue = part(turn / 8) + at;
        }
        level = l->floor + (l->ceiling - l->floor) * level;
        uint8_t r, g, b;
        if (l->rainbow || l->pattern == PAT_RAINBOW) hsv(hue, level, &r, &g, &b);
        else { r = l->r * level; g = l->g * level; b = l->b * level; }
        board_led_set(i, r * ring / 100, g * ring / 100, b * ring / 100);
        sum_r += r; sum_g += g; sum_b += b;
    }
    shown[0] = sum_r / BOARD_LEDS; shown[1] = sum_g / BOARD_LEDS; shown[2] = sum_b / BOARD_LEDS;
}

static const look_t *showing(void)
{
    static look_t plain;
    if (streaming) return NULL;                    // the stream's side mode: dark, whatever else is going on (Krem, 2026-11-26: the two notes at its start are the sign)
    if (!strcmp(cue, "starting")) { plain = (look_t){40, 40, 40, false, PAT_SOLID, 30, 0.05f, 0.05f, true}; return &plain; }
    if (!strcmp(cue, "listening")) return &looks[LOOK_LISTENING];
    if (!strcmp(cue, "thinking")) return &looks[LOOK_THINKING];
    if (!strcmp(cue, "tool")) return &looks[LOOK_TOOL];
    if (!strcmp(cue, "speaking")) return &looks[LOOK_SPEAKING];
    if (!strcmp(cue, "error")) { plain = (look_t){255, 0, 0, false, PAT_BLINK, 150, 0, 0.4f, true}; return &plain; }
    if (!strcmp(cue, "camera")) { plain = (look_t){255, 255, 255, false, PAT_BLINK, 150, 0, 0.5f, true}; return &plain; }   // a picture is about to be taken
    // The room going to Sapphire (POST /capture, up to a day) says so, as listen and the camera do (scouts, 2026-10-28)
    if (capture_active()) { plain = (look_t){255, 0, 60, false, PAT_PULSE, 20, 0.05f, 0.35f, true}; return &plain; }
    if (!strcmp(cue, "nolink") && light_in_hours()) return &looks[LOOK_NOLINK];
    if (backing) { plain = (look_t){255, 100, 0, false, PAT_PULSE, 30, 0.0f, 0.15f, true}; return &plain; }   // orange, soft: it lands at night
    if (held_until_us) {
        if (held_until_us > 0 && esp_timer_get_time() > held_until_us) held_until_us = 0;
        else return &held;
    }
    if (dark) return NULL;
    return &looks[light_in_hours() ? LOOK_RESTING : LOOK_NIGHT];
}

// Turned off, the ring is dark through every state: only the camera's warning
// and a capture show, because the room is owed them. The look is still worked out, so the
// glass's middle goes on saying when she listens.
static bool hidden(void) { return dark && strcmp(cue, "camera") && !capture_active(); }

static void light_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(lock, portMAX_DELAY);
        const look_t *l = strcmp(cue, "shown") ? showing() : NULL;
        if (!strcmp(cue, "shown")) { /* light_show painted it */ }
        else if (black(l)) { shown[0] = shown[1] = shown[2] = 0; board_leds_clear(); }
        else {
            draw_look(l, esp_timer_get_time() / 1e6);
            if (hidden()) board_leds_clear();
            else board_leds_show();
        }
        if (error_left && --error_left == 0) strcpy(cue, "idle");
        xSemaphoreGive(lock);
        frame++;
        vTaskDelay(pdMS_TO_TICKS(streaming ? 250 : 1000 / FPS));   // dark for a stream: nothing to animate
    }
}

// --- the doors ----------------------------------------------------------------------

void light_cue(const char *state)
{
    if (!have) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    error_left = strcmp(state, "error") ? 0 : ERROR_FRAMES;
    strlcpy(cue, state, sizeof cue);
    xSemaphoreGive(lock);
}

// The brain's last cue, kept even when sound was playing and it was not
// painted. After a sentence the ring returns to it: the turn is still hers.
static char brain[16] = "idle";

void light_cue_from_brain(const char *state)
{
    if (!have) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!strcmp(state, "thinking") || !strcmp(state, "tool") || !strcmp(state, "idle") || !strcmp(state, "error"))
        strlcpy(brain, state, sizeof brain);
    bool speaking = !strcmp(cue, "speaking");
    xSemaphoreGive(lock);
    // Sound playing is the board's own truth, and so is a question being heard
    // or sent: the turn she was cut off in still sends its tool, thinking and
    // idle, and they painted over the yellow of the new question (2026-10-11).
    if (!speaking && !wake_busy() && strcmp(light_cue_now(), "camera")) light_cue(state);   // nor over the camera's warning: the room is owed it
}

void light_speech_done(void)
{
    if (!have) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool turn_goes_on = !strcmp(brain, "thinking") || !strcmp(brain, "tool");
    bool mine = !strcmp(cue, "speaking");          // else the ring is someone else's by now: the wake word was said over her, or the camera warns
    char next[16];
    strlcpy(next, turn_goes_on ? brain : "idle", sizeof next);
    xSemaphoreGive(lock);
    if (mine) light_cue(next);
}

// The camera streams (camera_stream_start .. camera_stream_stop): dark in showing(), above every cue. Its own flag,
// not the person's "off" (dark, kept in flash): what the ring was before the stream is what it is after.
void light_camera_stream(bool on) { streaming = on; }

// After the camera's shot: back to the brain's cue, or idle.
void light_camera_done(void)
{
    if (!have) return;
    light_cue(light_turn_on() ? brain : "idle");
}

// A question has just been sent and the ring still says thinking by the
// board's own hand: if her cues passed meanwhile (not painted while it was
// sending), show where she is now.
void light_settle(void)
{
    if (!have || strcmp(cue, "thinking")) return;
    if (!strcmp(brain, "idle") || !strcmp(brain, "error") || !strcmp(brain, "tool")) light_cue(brain);
}

bool light_turn_on(void) { return !strcmp(brain, "thinking") || !strcmp(brain, "tool"); }

void light_show(int r, int g, int b, int seconds)
{
    if (!have) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    strcpy(cue, "shown");
    for (int i = 0; i < BOARD_LEDS; i++) board_led_set(i, r, g, b);
    board_leds_show();
    xSemaphoreGive(lock);
    vTaskDelay(pdMS_TO_TICKS(seconds * 1000));
    light_cue("idle");
}

static bool number(const cJSON *j, const char *name, float *out)
{
    const cJSON *v = cJSON_GetObjectItem(j, name);
    if (!cJSON_IsNumber(v)) return false;
    *out = (float)v->valuedouble;
    return true;
}

bool light_parse(const cJSON *json, look_t *out, const look_t *base)
{
    look_t l = base ? *base : looks[LOOK_RESTING];
    l.set = true;
    const cJSON *color = cJSON_GetObjectItem(json, "color");
    if (cJSON_IsString(color)) {
        const char *name = color->valuestring;
        if (!strcmp(name, "rainbow")) l.rainbow = true;
        else {
            bool known = false;
            for (size_t i = 0; i < sizeof COLORS / sizeof COLORS[0]; i++)
                if (!strcmp(COLORS[i].name, name)) { l.r = COLORS[i].r; l.g = COLORS[i].g; l.b = COLORS[i].b; known = true; }
            if (!known) return false;
            l.rainbow = false;
        }
    }
    float r, g, b;
    if (number(json, "r", &r) && number(json, "g", &g) && number(json, "b", &b)) {
        l.r = r; l.g = g; l.b = b; l.rainbow = false;
    }
    const cJSON *anim = cJSON_GetObjectItem(json, "animation");
    if (cJSON_IsString(anim)) {
        bool known = false;
        for (int i = 0; i < PAT_COUNT; i++)
            if (!strcmp(PATTERNS[i], anim->valuestring)) { l.pattern = i; known = true; }
        if (!known) return false;
    }
    float v;
    if (number(json, "bpm", &v)) l.bpm = v < 10 ? 10 : v > 120 ? 120 : (int)v;
    if (number(json, "floor", &v)) l.floor = v < 0 ? 0 : v > 1 ? 1 : v;
    if (number(json, "ceiling", &v)) l.ceiling = v < 0 ? 0 : v > 1 ? 1 : v;
    if (l.ceiling < l.floor) l.ceiling = l.floor;
    const cJSON *speed = cJSON_GetObjectItem(json, "speed");
    if (cJSON_IsString(speed)) l.bpm = !strcmp(speed->valuestring, "slow") ? 20 : !strcmp(speed->valuestring, "fast") ? 100 : 60;
    *out = l;
    return true;
}

// Kept across a restart: a ring someone turned off stays off. Saved by
// settings_save_soon, since the glass's corner and the keys call from PSRAM stacks.
static void set_dark(bool on)
{
    dark = on;
    if (settings.ring_off != on) { settings.ring_off = on; settings_save_soon(); }
}

void light_hold(const look_t *look, float seconds)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    held = *look;
    set_dark(false);
    held_until_us = seconds > 0 ? esp_timer_get_time() + (int64_t)(seconds * 1000000) : -1;
    xSemaphoreGive(lock);
}

void light_dark(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    set_dark(true);
    held_until_us = 0;
    xSemaphoreGive(lock);
}

void light_release(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    set_dark(false);
    held_until_us = 0;
    xSemaphoreGive(lock);
}

void light_set_look(look_slot_t slot, const look_t *look)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    looks[slot] = *look;
    xSemaphoreGive(lock);
}

const look_t *light_look(look_slot_t slot) { return &looks[slot]; }

void light_set_hours(int from_min, int until_min)
{
    if (from_min < 0 || from_min >= 1440 || until_min < 0 || until_min >= 1440) return;   // not a time of day: the hours stay as they were
    hours_from = from_min;
    hours_until = until_min;
}

bool light_in_hours(void)
{
    if (hours_from == hours_until) return true;
    time_t now = time(NULL);
    if (now < 1600000000) return true;             // the clock is not set yet: never dark for that
    struct tm t;
    localtime_r(&now, &t);
    int minute = t.tm_hour * 60 + t.tm_min;
    return hours_from < hours_until ? (minute >= hours_from && minute < hours_until)
                                    : (minute >= hours_from || minute < hours_until);
}

cJSON *light_json(const look_t *l)
{
    cJSON *j = cJSON_CreateObject();
    const char *name = color_name(l);
    if (name) cJSON_AddStringToObject(j, "color", name);
    else {
        cJSON *c = cJSON_AddArrayToObject(j, "color");
        cJSON_AddItemToArray(c, cJSON_CreateNumber(l->r));
        cJSON_AddItemToArray(c, cJSON_CreateNumber(l->g));
        cJSON_AddItemToArray(c, cJSON_CreateNumber(l->b));
    }
    cJSON_AddStringToObject(j, "animation", PATTERNS[l->pattern]);
    cJSON_AddNumberToObject(j, "bpm", l->bpm);
    cJSON_AddNumberToObject(j, "floor", (int)(l->floor * 100 + 0.5f) / 100.0);
    cJSON_AddNumberToObject(j, "ceiling", (int)(l->ceiling * 100 + 0.5f) / 100.0);
    return j;
}

const char *light_cue_now(void) { return cue; }
void light_current(uint8_t *r, uint8_t *g, uint8_t *b) { *r = shown[0]; *g = shown[1]; *b = shown[2]; }
bool light_is_dark(void) { return dark; }
void light_toggle_dark(void) { if (dark) light_release(); else light_dark(); }
void light_backup(bool on) { backing = on; }

cJSON *light_status(void)
{
    cJSON *j = cJSON_CreateObject();
    const look_t *l = showing();
    cJSON_AddStringToObject(j, "state", held_until_us ? "custom" : !strcmp(cue, "idle") ? "idle" : cue);
    cJSON_AddStringToObject(j, "animation", l && l->set ? PATTERNS[l->pattern] : "off");
    cJSON_AddBoolToObject(j, "blackout", black(l) || hidden());
    cJSON_AddBoolToObject(j, "off", dark);                 // turned off: no state shows either, until it is turned on
    cJSON_AddNumberToObject(j, "level", settings.ring);
    cJSON_AddBoolToObject(j, "in_hours", light_in_hours());
    return j;
}

cJSON *light_spec(void)
{
    cJSON *j = cJSON_CreateObject();
    cJSON *colors = cJSON_AddArrayToObject(j, "colors");
    for (size_t i = 0; i < sizeof COLORS / sizeof COLORS[0]; i++) cJSON_AddItemToArray(colors, cJSON_CreateString(COLORS[i].name));
    cJSON_AddItemToArray(colors, cJSON_CreateString("rainbow"));
    cJSON *anims = cJSON_AddObjectToObject(j, "animations");
    for (int i = 0; i < PAT_COUNT; i++) cJSON_AddStringToObject(anims, PATTERNS[i], PATTERN_HELP[i]);
    cJSON_AddItemToObject(j, "baseline_now", light_json(&looks[LOOK_RESTING]));
    cJSON_AddBoolToObject(j, "is_night", !light_in_hours());
    char hours[32];
    snprintf(hours, sizeof hours, "%02d:%02d-%02d:%02d", hours_from / 60, hours_from % 60, hours_until / 60, hours_until % 60);
    cJSON_AddStringToObject(j, "hours", hours);
    return j;
}

// --- flash ----------------------------------------------------------------------------

bool light_save(void)
{
    cJSON *j = cJSON_CreateObject();
    for (int i = 0; i < LOOK_COUNT; i++) cJSON_AddItemToObject(j, LIGHT_SLOTS[i], light_json(&looks[i]));
    cJSON_AddNumberToObject(j, "from", hours_from);
    cJSON_AddNumberToObject(j, "until", hours_until);
    char *text = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    nvs_handle_t h;
    bool ok = text && nvs_open("sat", NVS_READWRITE, &h) == ESP_OK;
    if (ok) {
        ok = nvs_set_str(h, "looks", text) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
    }
    cJSON_free(text);
    return ok;
}

void light_load(void)
{
    memcpy(looks, DEFAULTS, sizeof looks);
    nvs_handle_t h;
    if (nvs_open("sat", NVS_READONLY, &h) != ESP_OK) return;
    size_t size = 0;
    if (nvs_get_str(h, "looks", NULL, &size) == ESP_OK && size < 4000) {
        char *text = malloc(size);
        if (text && nvs_get_str(h, "looks", text, &size) == ESP_OK) {
            cJSON *j = cJSON_Parse(text);
            if (j) {
                for (int i = 0; i < LOOK_COUNT; i++) {
                    const cJSON *one = cJSON_GetObjectItem(j, LIGHT_SLOTS[i]);
                    look_t l;
                    if (one && light_parse(one, &l, &DEFAULTS[i])) looks[i] = l;
                }
                float f, u;
                if (number(j, "from", &f) && number(j, "until", &u) && f >= 0 && f < 1440 && u >= 0 && u < 1440) { hours_from = (int)f; hours_until = (int)u; }
                cJSON_Delete(j);
            }
        }
        free(text);
    }
    nvs_close(h);
}

void light_start(void)
{
    lock = xSemaphoreCreateMutex();
    light_load();
    dark = settings.ring_off;
    have = board_leds_start();                 // after board_init: the pendant's expander is up, the speaker's ring's RMT starts
    if (!have) return;
    task_in_psram(light_task, "light", 3072, 6, 1);   // core 1, above the server and the card: the light never freezes; its stack in PSRAM: it only talks I2C (light_save runs on the server's task)
}
