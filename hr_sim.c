#include <furi.h>
#include <furi_hal_bt.h>
#include <furi_hal_random.h>
#include <gui/gui.h>
#include <bt/bt_service/bt.h>
#include <storage/storage.h>

#include "hr_profile.h"

#define BPM_MIN         30
#define BPM_MAX         220
#define BPM_DEFAULT     72
#define TICK_MS         1000
#define KEYS_STORAGE    APP_DATA_PATH(".hr_sim.keys")
#define WORKOUT_CYCLE_S 720

typedef enum {
    ModeManual,
    ModeWander,
    ModeWorkout,
    ModeCount,
} Mode;

typedef enum {
    ContactNotSupported,
    ContactOff,
    ContactOn,
    ContactCount,
} Contact;

static const char* const mode_names[ModeCount] = {"Manual", "Wander", "Workout"};
static const char* const contact_names[ContactCount] = {"n/a", "off", "on"};

typedef enum {
    EventTypeTick,
    EventTypeInput,
} EventType;

typedef struct {
    EventType type;
    InputEvent input;
} HrSimEvent;

typedef struct {
    FuriMutex* mutex;
    FuriMessageQueue* queue;
    FuriTimer* timer;
    Gui* gui;
    ViewPort* view_port;
    Bt* bt;
    FuriHalBleProfileBase* profile;

    HrLinkState link;
    Mode mode;
    Contact contact;
    bool paused;
    bool rr_enabled;
    bool beat;
    float bpm;
    int32_t target;
    uint32_t mode_seconds;
    const char* phase;
    uint32_t sent;
} HrSimApp;

// 7x6 heart, one byte per row, LSB is the leftmost pixel
static const uint8_t heart_rows[] = {0x36, 0x7F, 0x7F, 0x3E, 0x1C, 0x08};

static void draw_heart(Canvas* canvas, int32_t x, int32_t y, uint8_t scale) {
    for(uint8_t row = 0; row < COUNT_OF(heart_rows); row++) {
        for(uint8_t col = 0; col < 7; col++) {
            if(heart_rows[row] & (1 << col)) {
                canvas_draw_box(canvas, x + col * scale, y + row * scale, scale, scale);
            }
        }
    }
}

static const char* link_text(HrLinkState link) {
    switch(link) {
    case HrLinkSubscribed:
        return "Subscribed";
    case HrLinkConnected:
        return "Connected";
    default:
        return "Advertising";
    }
}

static void draw_callback(Canvas* canvas, void* ctx) {
    HrSimApp* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    char buf[32];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 0, 10, "HR Sim");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 128, 1, AlignRight, AlignTop, link_text(app->link));
    canvas_draw_line(canvas, 0, 13, 127, 13);

    if(!app->paused && app->beat) draw_heart(canvas, 6, 22, 2);

    canvas_set_font(canvas, FontBigNumbers);
    snprintf(buf, sizeof(buf), "%d", (int)(app->bpm + 0.5f));
    canvas_draw_str(canvas, 28, 37, buf);
    uint16_t bpm_width = canvas_string_width(canvas, buf);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 28 + bpm_width + 3, 37, "bpm");

    snprintf(buf, sizeof(buf), "< %s >", mode_names[app->mode]);
    canvas_draw_str(canvas, 0, 51, buf);
    if(app->mode == ModeWorkout) {
        snprintf(
            buf,
            sizeof(buf),
            "%s %lu:%02lu",
            app->phase,
            (app->mode_seconds % WORKOUT_CYCLE_S) / 60,
            (app->mode_seconds % WORKOUT_CYCLE_S) % 60);
    } else {
        snprintf(buf, sizeof(buf), "set %ld", app->target);
    }
    canvas_draw_str_aligned(canvas, 128, 51, AlignRight, AlignBottom, buf);

    if(app->paused) {
        canvas_draw_str(canvas, 0, 63, "PAUSED (no notify)");
    } else {
        snprintf(
            buf,
            sizeof(buf),
            "skin:%s RR:%s #%lu",
            contact_names[app->contact],
            app->rr_enabled ? "on" : "off",
            app->sent);
        canvas_draw_str(canvas, 0, 63, buf);
    }

    furi_mutex_release(app->mutex);
}

static void input_callback(InputEvent* input, void* ctx) {
    HrSimApp* app = ctx;
    HrSimEvent event = {.type = EventTypeInput, .input = *input};
    furi_message_queue_put(app->queue, &event, FuriWaitForever);
}

static void timer_callback(void* ctx) {
    HrSimApp* app = ctx;
    HrSimEvent event = {.type = EventTypeTick};
    furi_message_queue_put(app->queue, &event, 0);
}

static int32_t random_range(int32_t min, int32_t max) {
    return min + (int32_t)(furi_hal_random_get() % (uint32_t)(max - min + 1));
}

static float clamp_bpm(float bpm) {
    if(bpm < BPM_MIN) return BPM_MIN;
    if(bpm > BPM_MAX) return BPM_MAX;
    return bpm;
}

// 2 min warmup, 4x (1 min push / 1 min recover), 2 min cooldown, then loops
static float workout_target(uint32_t seconds, const char** phase) {
    uint32_t t = seconds % WORKOUT_CYCLE_S;
    if(t < 120) {
        *phase = "warmup";
        return 75.0f + 55.0f * t / 120.0f;
    }
    if(t < 600) {
        bool push = ((t - 120) % 120) < 60;
        *phase = push ? "push" : "recover";
        return push ? 165.0f : 125.0f;
    }
    *phase = "cooldown";
    return 125.0f - 45.0f * (t - 600) / 120.0f;
}

static void step_towards(HrSimApp* app, float target, float max_step) {
    float delta = target - app->bpm;
    if(delta > max_step) delta = max_step;
    if(delta < -max_step) delta = -max_step;
    app->bpm = clamp_bpm(app->bpm + delta + random_range(-10, 10) / 10.0f);
}

static void send_measurement(HrSimApp* app) {
    HrMeasurement m = {
        .bpm = (uint8_t)(app->bpm + 0.5f),
        .contact_supported = app->contact != ContactNotSupported,
        .contact_detected = app->contact == ContactOn,
    };
    if(app->rr_enabled) {
        // One notification per second, so report as many beats as fit in it
        m.rr_count = m.bpm >= 120 ? 2 : 1;
        for(uint8_t i = 0; i < m.rr_count; i++) {
            float rr = 60.0f * 1024.0f / m.bpm;
            m.rr[i] = (uint16_t)(rr * (1.0f + random_range(-30, 30) / 1000.0f));
        }
    }
    ble_profile_hr_notify(app->profile, &m);
    if(app->link == HrLinkSubscribed) app->sent++;
}

static void tick(HrSimApp* app) {
    app->link = ble_profile_hr_get_link_state(app->profile);
    app->mode_seconds++;
    switch(app->mode) {
    case ModeManual:
        app->bpm = app->target;
        break;
    case ModeWander:
        step_towards(app, app->bpm + (app->target - app->bpm) * 0.1f + random_range(-2, 2), 3.0f);
        break;
    case ModeWorkout:
        step_towards(app, workout_target(app->mode_seconds, &app->phase), 4.0f);
        break;
    default:
        break;
    }

    ble_profile_hr_update_battery(app->profile);

    if(app->paused) return;
    app->beat = !app->beat;
    // Safe to always update: the stack only sends notifications to subscribed clients
    send_measurement(app);
}

static void set_mode(HrSimApp* app, Mode mode) {
    app->mode = mode;
    app->mode_seconds = 0;
    app->target = (int32_t)(app->bpm + 0.5f);
    workout_target(0, &app->phase);
}

static void adjust_target(HrSimApp* app, int32_t delta) {
    if(app->mode == ModeWorkout) return;
    app->target = (int32_t)clamp_bpm(app->target + delta);
    if(app->mode == ModeManual) app->bpm = app->target;
}

// Returns false when the app should exit
static bool handle_input(HrSimApp* app, const InputEvent* input) {
    if(input->type == InputTypeShort || input->type == InputTypeRepeat) {
        int32_t step = input->type == InputTypeRepeat ? 5 : 1;
        switch(input->key) {
        case InputKeyUp:
            adjust_target(app, step);
            break;
        case InputKeyDown:
            adjust_target(app, -step);
            break;
        default:
            break;
        }
    }

    if(input->type == InputTypeShort) {
        switch(input->key) {
        case InputKeyLeft:
            set_mode(app, (app->mode + ModeCount - 1) % ModeCount);
            break;
        case InputKeyRight:
            set_mode(app, (app->mode + 1) % ModeCount);
            break;
        case InputKeyOk:
            app->paused = !app->paused;
            break;
        case InputKeyBack:
            return false;
        default:
            break;
        }
    } else if(input->type == InputTypeLong) {
        switch(input->key) {
        case InputKeyOk:
            app->contact = (app->contact + 1) % ContactCount;
            break;
        case InputKeyLeft:
            app->rr_enabled = !app->rr_enabled;
            break;
        default:
            break;
        }
    }
    return true;
}

static HrSimApp* hr_sim_alloc(void) {
    HrSimApp* app = malloc(sizeof(HrSimApp));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->queue = furi_message_queue_alloc(8, sizeof(HrSimEvent));
    app->bpm = BPM_DEFAULT;
    app->target = BPM_DEFAULT;
    app->contact = ContactOn;
    app->rr_enabled = true;
    workout_target(0, &app->phase);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, draw_callback, app);
    view_port_input_callback_set(app->view_port, input_callback, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);

    // Same dance as the stock BLE remote: drop the current link, let core2 flush NVM, swap profile
    app->bt = furi_record_open(RECORD_BT);
    bt_disconnect(app->bt);
    furi_delay_ms(200);
    bt_keys_storage_set_storage_path(app->bt, KEYS_STORAGE);
    app->profile = bt_profile_start(app->bt, ble_profile_hr, NULL);
    furi_check(app->profile);
    furi_hal_bt_start_advertising();

    app->timer = furi_timer_alloc(timer_callback, FuriTimerTypePeriodic, app);
    furi_timer_start(app->timer, furi_ms_to_ticks(TICK_MS));
    return app;
}

static void hr_sim_free(HrSimApp* app) {
    furi_timer_stop(app->timer);
    furi_timer_free(app->timer);

    bt_disconnect(app->bt);
    furi_delay_ms(200);
    bt_keys_storage_set_default_path(app->bt);
    furi_check(bt_profile_restore_default(app->bt));
    furi_record_close(RECORD_BT);

    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);
    furi_record_close(RECORD_GUI);

    furi_message_queue_free(app->queue);
    furi_mutex_free(app->mutex);
    free(app);
}

int32_t hr_sim_app(void* p) {
    UNUSED(p);
    HrSimApp* app = hr_sim_alloc();

    HrSimEvent event;
    bool running = true;
    while(running) {
        if(furi_message_queue_get(app->queue, &event, FuriWaitForever) != FuriStatusOk) continue;
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(event.type == EventTypeTick) {
            tick(app);
        } else {
            running = handle_input(app, &event.input);
        }
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);
    }

    hr_sim_free(app);
    return 0;
}
