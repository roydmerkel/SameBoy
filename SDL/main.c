#include <stdbool.h>
#include <stdio.h>
#include <signal.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <SDL.h>
#include <Core/gb.h>
#include "open_dialog/open_dialog.h"
#include "utils.h"
#include "gui.h"
#include "shader.h"
#include "audio/audio.h"
#include "console.h"
#include "save_png/save_png.h"

#ifdef _WIN32
#include <Windows.h>
#include "windows_associations.h"
#endif

#ifndef GB_DISABLE_WEBSOCKET
#ifdef _WIN32
#include <string.h>
#define strcasecmpwrap  _stricmp
#define strncasecmpwrap _strnicmp
#else
#include <strings.h>
#define strcasecmpwrap  strcasecmp
#define strncasecmpwrap strncasecmp
#endif
#include <stdio.h>
#include <SDL_mutex.h>
#endif

static bool stop_on_start = false;
GB_gameboy_t gb;
#ifndef GB_DISABLE_WEBSOCKET
LWS_interface_t lws;
SDL_Thread* lws_thread = NULL;
bool lws_quit = false;

static pthread_mutex_t* lines_lock = NULL;
static pthread_cond_t* lines_cond = NULL;
static fifo_t* lines;
static void (*line_ready_callback)(void) = NULL;
static void (*add_entry)(fifo_t* fifo, const char* content) = NULL;

#endif
static bool paused = false;
static uint32_t pixel_buffer_1[256 * 224], pixel_buffer_2[256 * 224];
static uint32_t *active_pixel_buffer = pixel_buffer_1, *previous_pixel_buffer = pixel_buffer_2;
static bool underclock_down = false, rewind_down = false, do_rewind = false, rewind_paused = false, turbo_down = false;
static bool rapid_a = false, rapid_b = false;
static uint8_t rapid_a_count = 0, rapid_b_count = 0;
static double clock_mutliplier = 1.0;
static bool pending_screenshot = false;

char *filename = NULL;
static typeof(free) *free_function = NULL;
static char *battery_save_path_ptr = NULL;
static SDL_GLContext gl_context = NULL;
static bool console_supported = false;
static bool battery_dirty = false;
static unsigned battery_timer = 0;

#ifndef GB_DISABLE_WEBSOCKET
int lws_thread_func(void* data)
{
    //While the program is not over
    while (lws_quit == false)
    {
        LWS_service(&lws);
    }

    return 0;
}
#endif

bool uses_gl(void)
{
    return gl_context;
}

void rerender_screen(void)
{
    render_texture(active_pixel_buffer, configuration.blending_mode? previous_pixel_buffer : NULL);
#ifdef _WIN32
    /* Required for some Windows 10 machines, god knows why */
    render_texture(active_pixel_buffer, configuration.blending_mode? previous_pixel_buffer : NULL);
#endif
}

void set_filename(const char *new_filename, typeof(free) *new_free_function)
{
    if (filename && free_function) {
        free_function(filename);
    }
    filename = (char *) new_filename;
    free_function = new_free_function;
    GB_rewind_reset(&gb);
}

static char *completer(const char *substring, uintptr_t *context)
{
    if (!GB_is_inited(&gb)) return NULL;
    char *temp = strdup(substring);
    char *ret = GB_debugger_complete_substring(&gb, temp, context);
    free(temp);
    return ret;
}

static void log_callback(GB_gameboy_t *gb, const char *string, GB_log_attributes_t attributes)
{
    CON_attributes_t con_attributes = {0,};
    con_attributes.bold = attributes & GB_LOG_BOLD;
    con_attributes.underline = attributes & GB_LOG_UNDERLINE;
    if (attributes & GB_LOG_DASHED_UNDERLINE) {
        while (*string) {
            con_attributes.underline ^= true;
            CON_attributed_printf("%c", &con_attributes, *string);
            string++;
        }
    }
    else {
        CON_attributed_print(string, &con_attributes);
    }
}

static void handle_eof(void)
{
    CON_set_async_prompt("");
    char *line = CON_readline("Quit? [y]/n > ");
    if (line[0] == 'n' || line[0] == 'N') {
        free(line);
        CON_set_async_prompt("> ");
    }
    else {
        exit(0);
    }
}

static char *input_callback(GB_gameboy_t *gb)
{
    if (CON_no_csi_mode()) {
        fprintf(stdout, "> ");
        fflush(stdout);
    }
#ifdef _WIN32
    DWORD pid;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid == GetCurrentProcessId()) {
        BringWindowToTop(GetConsoleWindow());
    }
#endif
retry: {
    CON_set_async_prompt("Stopped> ");
    char *ret = CON_readline_async();
    if (!ret) {
#ifdef _WIN32
        HWND window = GetConsoleWindow();
        if (pending_command == GB_SDL_HIDE_DEBUGGER_COMMAND || !window) return strdup("c");
        ShowWindow(window, SW_SHOW);
#endif
        SDL_Event event;
        SDL_WaitEvent(&event);

        if (pending_command == GB_SDL_QUIT_COMMAND) {
            return strdup("c");
        }
        switch (event.type) {
#ifndef GB_DISABLE_WEBSOCKET
            case SDL_USEREVENT:
                handle_lws_sdl_userevent(&(event.user));
                break;
#endif
            case SDL_DISPLAYEVENT:
                update_swap_interval();
                break;
                
            case SDL_WINDOWEVENT: {
                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    screen_manually_resized = true;
                    update_viewport();
                }
                if (event.window.type == SDL_WINDOWEVENT_MOVED
#if SDL_COMPILEDVERSION > 2018
                    || event.window.type == SDL_WINDOWEVENT_DISPLAY_CHANGED
#endif
                    ) {
                    update_swap_interval();
                }
                rerender_screen();
                break;
            }
            case SDL_QUIT:
                pending_command = GB_SDL_QUIT_COMMAND;
                return strdup("c");
            case SDL_KEYDOWN:
                fputc('\a', stdout);
                fflush(stdout);
                break;
            default:
                break;
        }
        goto retry;
    }
    if (strcmp(ret, CON_EOF) == 0) {
        free(ret);
        handle_eof();
        goto retry;
    }
    else if (!CON_no_csi_mode()) {
        CON_attributes_t attributes = {.bold = true};
        CON_attributed_printf("> %s\n", &attributes, ret);
    }
    CON_set_async_prompt("> ");
    return ret;
}
}

static char *async_input_callback(GB_gameboy_t *gb)
{
retry: {
    char *ret = CON_readline_async();
    if (ret && strcmp(ret, CON_EOF) == 0) {
        handle_eof();
        free(ret);
        goto retry;
    }
    else if (ret) {
        CON_attributes_t attributes = {.bold = true};
        CON_attributed_printf("> %s\n", &attributes, ret);
    }
    return ret;
}
}


static char *captured_log = NULL;

static void log_capture_callback(GB_gameboy_t *gb, const char *string, GB_log_attributes_t attributes)
{
    size_t current_len = strlen(captured_log);
    size_t len_to_add = strlen(string);
    captured_log = realloc(captured_log, current_len + len_to_add + 1);
    memcpy(captured_log + current_len, string, len_to_add);
    captured_log[current_len + len_to_add] = 0;
}

static void *start_capturing_logs(void)
{
    void *previous = captured_log;
    captured_log = malloc(1);
    captured_log[0] = 0;
    GB_set_log_callback(&gb, log_capture_callback);
    return previous;
}

static void end_capturing_logs(bool show_popup, bool should_exit, uint32_t popup_flags, const char *title, void *previous)
{
    if (!previous) {
        GB_set_log_callback(&gb, console_supported? log_callback : NULL);
    }
    if (captured_log[0] != 0) {
        if (show_popup) {
            SDL_ShowSimpleMessageBox(popup_flags, title, captured_log, window);
        }
        if (should_exit) {
            exit(1);
        }
    }
    free(captured_log);
    captured_log = previous;
}

static void update_palette(void)
{
    GB_set_palette(&gb, current_dmg_palette());
}

static void screen_size_changed(bool resize_window)
{
    SDL_DestroyTexture(texture);
    texture = SDL_CreateTexture(renderer, SDL_GetWindowPixelFormat(window), SDL_TEXTUREACCESS_STREAMING,
                                GB_get_screen_width(&gb), GB_get_screen_height(&gb));
    
    SDL_SetWindowMinimumSize(window, GB_get_screen_width(&gb), GB_get_screen_height(&gb));
    
    if (resize_window) {
        signed current_window_width, current_window_height;
        SDL_GetWindowSize(window, &current_window_width, &current_window_height);

        signed width = GB_get_screen_width(&gb) * configuration.default_scale;
        signed height = GB_get_screen_height(&gb) * configuration.default_scale;
        signed x, y;
        SDL_GetWindowPosition(window, &x, &y);
        SDL_SetWindowSize(window, width, height);
        SDL_SetWindowPosition(window, x - (width - current_window_width) / 2, y - (height - current_window_height) / 2);
    }
    
    update_viewport();
}

static void open_menu(void)
{
    bool audio_playing = GB_audio_is_playing();
    if (audio_playing) {
        GB_audio_set_paused(true);
    }
    size_t previous_width = GB_get_screen_width(&gb);
    size_t previous_height = GB_get_screen_height(&gb);
    run_gui(true);
    rerender_screen();
    SDL_ShowCursor(SDL_DISABLE);
    if (audio_playing) {
        GB_audio_set_paused(false);
    }
    GB_set_color_correction_mode(&gb, configuration.color_correction_mode);
    GB_set_light_temperature(&gb, (configuration.color_temperature - 10.0) / 10.0);
    GB_set_interference_volume(&gb, configuration.interference_volume / 100.0);
    GB_set_border_mode(&gb, configuration.border_mode);
    update_palette();
    GB_set_highpass_filter_mode(&gb, configuration.highpass_mode);
    GB_set_rewind_length(&gb, configuration.rewind_length);
    GB_set_rtc_mode(&gb, configuration.rtc_mode);
    GB_set_turbo_cap(&gb, configuration.turbo_cap / 4.0);
    if (previous_width != GB_get_screen_width(&gb)) {
        signed current_window_width, current_window_height;
        SDL_GetWindowSize(window, &current_window_width, &current_window_height);

        screen_size_changed(current_window_width == previous_width * configuration.default_scale &&
                            current_window_height == previous_height * configuration.default_scale);
    }
}

static void console_line_ready(void)
{
    static SDL_Event event = {
        .type = SDL_USEREVENT
    };
    SDL_PushEvent(&event);
}

static void configure_console(void)
{
    CON_set_async_prompt("> ");
    CON_set_repeat_empty(true);
    CON_set_line_ready_callback(console_line_ready);
    GB_set_log_callback(&gb, log_callback);
    GB_set_input_callback(&gb, input_callback);
    GB_set_async_input_callback(&gb, async_input_callback);
}

static void save_screenshot(void)
{
    static char png_path[PATH_MAX] = {0,};
    time_t now = time(NULL);
    struct tm *local = localtime(&now);
    char timestring[20];
    strftime(timestring, sizeof(timestring), "%Y-%m-%d %H.%M.%S", local);
    
    replace_extension(filename, strlen(filename), png_path, "");
    snprintf(png_path + strlen(png_path), sizeof(png_path) - 1 - strlen(png_path), " %s.png", timestring);
    
    unsigned i = 2;
    while (access(png_path, F_OK) == 0) {
        replace_extension(filename, strlen(filename), png_path, "");
        snprintf(png_path + strlen(png_path), sizeof(png_path) - 1 - strlen(png_path), " %s %u.png", timestring, i);
        i++;
    }
    
    if (save_png(png_path, GB_get_screen_width(&gb), GB_get_screen_height(&gb), active_pixel_buffer, pixel_format)) {
        show_osd_text("Screenshot saved");
    }
    else {
        show_osd_text("Failed to save screenshot");
    }
}

static void handle_events(GB_gameboy_t *gb)
{
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
#ifndef GB_DISABLE_WEBSOCKET
            case SDL_USEREVENT:
                handle_lws_sdl_userevent(&(event.user));
                break;
#endif
            case SDL_DISPLAYEVENT:
                update_swap_interval();
                break;
            case SDL_QUIT:
                pending_command = GB_SDL_QUIT_COMMAND;
                break;
                
            case SDL_DROPFILE: {
                if (GB_is_save_state(event.drop.file)) {
                    dropped_state_file = event.drop.file;
                    pending_command = GB_SDL_LOAD_STATE_FROM_FILE_COMMAND;
                }
                else {
                    set_filename(event.drop.file, SDL_free);
                    pending_command = GB_SDL_NEW_FILE_COMMAND;
                }
                break;
            }
                
            case SDL_WINDOWEVENT: {
                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    screen_manually_resized = true;
                    update_viewport();
                }
                if (event.window.type == SDL_WINDOWEVENT_MOVED
#if SDL_COMPILEDVERSION > 2018
                    || event.window.type == SDL_WINDOWEVENT_DISPLAY_CHANGED
#endif
                    ) {
                    update_swap_interval();
                }
                break;
            }
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                if (GB_has_accelerometer(gb) && configuration.allow_mouse_controls) {
                    GB_set_key_state(gb, GB_KEY_A, event.type == SDL_MOUSEBUTTONDOWN);
                }
                break;
            }
                
            case SDL_MOUSEMOTION: {
                if (GB_has_accelerometer(gb) && configuration.allow_mouse_controls) {
                    signed x = event.motion.x;
                    signed y = event.motion.y;
                    convert_mouse_coordinates(&x, &y);
                    x = SDL_max(SDL_min(x, 160), 0);
                    y = SDL_max(SDL_min(y, 144), 0);
                    GB_set_accelerometer_values(gb, (x - 80) / -80.0, (y - 72) / -72.0);
                }
                break;
            }
                
            case SDL_JOYDEVICEREMOVED:
                if (joystick && event.jdevice.which == SDL_JoystickInstanceID(joystick)) {
                    SDL_JoystickClose(joystick);
                    joystick = NULL;
                }
            case SDL_JOYDEVICEADDED:
                connect_joypad();
                break;
                
            case SDL_JOYBUTTONUP:
            case SDL_JOYBUTTONDOWN: {
                joypad_button_t button = get_joypad_button(event.jbutton.button);
                if ((GB_key_t) button < GB_KEY_MAX) {
                    GB_set_key_state(gb, (GB_key_t) button, event.type == SDL_JOYBUTTONDOWN);
                }
                else if (button == JOYPAD_BUTTON_TURBO) {
                    GB_audio_clear_queue();
                    turbo_down = event.type == SDL_JOYBUTTONDOWN;
                    GB_set_turbo_mode(gb, turbo_down, turbo_down && rewind_down);
                    SDL_GL_SetSwapInterval(turbo_down? 0 : configuration.vsync_mode);
                }
                else if (button == JOYPAD_BUTTON_SLOW_MOTION) {
                    underclock_down = event.type == SDL_JOYBUTTONDOWN;
                }
                else if (button == JOYPAD_BUTTON_REWIND) {
                    rewind_down = event.type == SDL_JOYBUTTONDOWN;
                    if (event.type == SDL_JOYBUTTONUP) {
                        rewind_paused = false;
                    }
                    GB_set_turbo_mode(gb, turbo_down, turbo_down && rewind_down);
                    SDL_GL_SetSwapInterval(turbo_down? 0 : configuration.vsync_mode);
                }
                else if (button == JOYPAD_BUTTON_MENU && event.type == SDL_JOYBUTTONDOWN) {
                    open_menu();
                }
                else if ((button == JOYPAD_BUTTON_HOTKEY_1 || button == JOYPAD_BUTTON_HOTKEY_2) && event.type == SDL_JOYBUTTONDOWN) {
                    hotkey_action_t action = configuration.hotkey_actions[button - JOYPAD_BUTTON_HOTKEY_1];
                    switch (action) {
                        case HOTKEY_NONE:
                            break;
                        case HOTKEY_PAUSE:
                            paused = !paused;
                            if (paused) {
                                GB_save_battery(gb, battery_save_path_ptr);
                            }
                            break;
                        case HOTKEY_MUTE:
                            GB_audio_set_paused(GB_audio_is_playing());
                            break;
                        case HOTKEY_RESET:
                            pending_command = GB_SDL_RESET_COMMAND;
                            break;
                        case HOTKEY_QUIT:
                            pending_command = GB_SDL_QUIT_COMMAND;
                            break;
                        default:
                            command_parameter = (action - HOTKEY_SAVE_STATE_1) / 2 + 1;
                            pending_command = ((action - HOTKEY_SAVE_STATE_1) % 2)? GB_SDL_LOAD_STATE_COMMAND:GB_SDL_SAVE_STATE_COMMAND;
                            break;
                        case HOTKEY_SAVE_STATE_10:
                            command_parameter = 0;
                            pending_command = GB_SDL_SAVE_STATE_COMMAND;
                            break;
                        case HOTKEY_LOAD_STATE_10:
                            command_parameter = 0;
                            pending_command = GB_SDL_LOAD_STATE_COMMAND;
                            break;
                    }
                }
                else if (button == JOYPAD_BUTTON_RAPID_A) {
                    rapid_a = event.type == SDL_JOYBUTTONDOWN;
                    rapid_a_count = 0;
                    GB_set_key_state(gb, GB_KEY_A, event.type == SDL_JOYBUTTONDOWN);
                }
                else if (button == JOYPAD_BUTTON_RAPID_B) {
                    rapid_b = event.type == SDL_JOYBUTTONDOWN;
                    rapid_b_count = 0;
                    GB_set_key_state(gb, GB_KEY_B, event.type == SDL_JOYBUTTONDOWN);
                }
            }
            break;
                
            case SDL_JOYAXISMOTION: {
                static bool axis_active[2] = {false, false};
                static double accel_values[2] = {0, 0};
                static double axis_values[2] = {0, 0};
                joypad_axis_t axis = get_joypad_axis(event.jaxis.axis);
                if (axis == JOYPAD_AXISES_X) {
                    if (GB_has_accelerometer(gb)) {
                        accel_values[0] = event.jaxis.value / (double)32768.0;
                        GB_set_accelerometer_values(gb, -accel_values[0], -accel_values[1]);
                    }
                    else if (configuration.use_faux_analog_inputs) {
                        axis_values[0] = event.jaxis.value / (double)32768.0;
                    }
                    else if (event.jaxis.value > JOYSTICK_HIGH) {
                        axis_active[0] = true;
                        GB_set_use_faux_analog_inputs(gb, 0, false);
                        GB_set_key_state(gb, GB_KEY_RIGHT, true);
                        GB_set_key_state(gb, GB_KEY_LEFT, false);
                    }
                    else if (event.jaxis.value < -JOYSTICK_HIGH) {
                        axis_active[0] = true;
                        GB_set_use_faux_analog_inputs(gb, 0, false);
                        GB_set_key_state(gb, GB_KEY_RIGHT, false);
                        GB_set_key_state(gb, GB_KEY_LEFT, true);
                    }
                    else if (axis_active[0] && event.jaxis.value < JOYSTICK_LOW && event.jaxis.value > -JOYSTICK_LOW) {
                        axis_active[0] = false;
                        GB_set_key_state(gb, GB_KEY_RIGHT, false);
                        GB_set_key_state(gb, GB_KEY_LEFT, false);
                    }
                }
                else if (axis == JOYPAD_AXISES_Y) {
                    if (GB_has_accelerometer(gb)) {
                        accel_values[1] = event.jaxis.value / (double)32768.0;
                        GB_set_accelerometer_values(gb, -accel_values[0], -accel_values[1]);
                    }
                    else if (configuration.use_faux_analog_inputs) {
                        axis_values[1] = event.jaxis.value / (double)32768.0;
                    }
                    else if (event.jaxis.value > JOYSTICK_HIGH) {
                        axis_active[1] = true;
                        GB_set_use_faux_analog_inputs(gb, 0, false);
                        GB_set_key_state(gb, GB_KEY_DOWN, true);
                        GB_set_key_state(gb, GB_KEY_UP, false);
                    }
                    else if (event.jaxis.value < -JOYSTICK_HIGH) {
                        axis_active[1] = true;
                        GB_set_use_faux_analog_inputs(gb, 0, false);
                        GB_set_key_state(gb, GB_KEY_DOWN, false);
                        GB_set_key_state(gb, GB_KEY_UP, true);
                    }
                    else if (axis_active[1] && event.jaxis.value < JOYSTICK_LOW && event.jaxis.value > -JOYSTICK_LOW) {
                        axis_active[1] = false;
                        GB_set_key_state(gb, GB_KEY_DOWN, false);
                        GB_set_key_state(gb, GB_KEY_UP, false);
                    }
                }
                if (configuration.use_faux_analog_inputs && !GB_has_accelerometer(gb)) {
                    GB_set_use_faux_analog_inputs(gb, 0, true);
                    GB_set_faux_analog_inputs(gb, 0, axis_values[0], axis_values[1]);
                }
                break;
            }
                
            case SDL_JOYHATMOTION: {
                uint8_t value = event.jhat.value;
                int8_t updown =
                value == SDL_HAT_LEFTUP || value == SDL_HAT_UP || value == SDL_HAT_RIGHTUP ? -1 : (value == SDL_HAT_LEFTDOWN || value == SDL_HAT_DOWN || value == SDL_HAT_RIGHTDOWN ? 1 : 0);
                int8_t leftright =
                value == SDL_HAT_LEFTUP || value == SDL_HAT_LEFT || value == SDL_HAT_LEFTDOWN ? -1 : (value == SDL_HAT_RIGHTUP || value == SDL_HAT_RIGHT || value == SDL_HAT_RIGHTDOWN ? 1 : 0);
                
                GB_set_use_faux_analog_inputs(gb, 0, false);
                GB_set_key_state(gb, GB_KEY_LEFT, leftright == -1);
                GB_set_key_state(gb, GB_KEY_RIGHT, leftright == 1);
                GB_set_key_state(gb, GB_KEY_UP, updown == -1);
                GB_set_key_state(gb, GB_KEY_DOWN, updown == 1);
                break;
            };
                
            case SDL_KEYDOWN:
                switch (event_hotkey_code(&event)) {
                    case SDL_SCANCODE_ESCAPE: {
                        open_menu();
                        break;
                    }
                    case SDL_SCANCODE_C:
                        if (event.type == SDL_KEYDOWN && (event.key.keysym.mod & KMOD_CTRL)) {
                            pending_command = GB_SDL_DEBUGGER_INTERRUPT_COMMAND;
                        }
                        break;
                        
                    case SDL_SCANCODE_R:
                        if (event.key.keysym.mod & MODIFIER) {
                            pending_command = GB_SDL_RESET_COMMAND;
                            paused = false;
                        }
                        break;
                        
                    case SDL_SCANCODE_O: {
                        if (event.key.keysym.mod & MODIFIER) {
#ifdef _WIN32
                            SDL_SetWindowFullscreen(window, 0);
#endif
                            char *filename = do_open_rom_dialog();
                            if (filename) {
                                set_filename(filename, free);
                                pending_command = GB_SDL_NEW_FILE_COMMAND;
                            }
                        }
                        break;
                    }
                        
                    case SDL_SCANCODE_P:
                        if (event.key.keysym.mod & MODIFIER) {
                            paused = !paused;
                            if (paused) {
                                GB_save_battery(gb, battery_save_path_ptr);
                            }
                        }
                        break;
                    case SDL_SCANCODE_M:
                        if (event.key.keysym.mod & MODIFIER) {
#ifdef __APPLE__
                            // Can't override CMD+M (Minimize) in SDL
                            if (!(event.key.keysym.mod & KMOD_SHIFT)) {
                                break;
                            }
#endif
                            GB_audio_set_paused(GB_audio_is_playing());
                        }
                        break;
#ifdef __APPLE__
                    case SDL_SCANCODE_S:
                        if (!(event.key.keysym.mod & MODIFIER)) break;
#else
                    case SDL_SCANCODE_F12:
#endif
                        if (osd_countdown && configuration.osd) {
                            pending_screenshot = true;
                            break;
                        }
                        
                        save_screenshot();
                        break;
                        
                    case SDL_SCANCODE_F:
                        if (event.key.keysym.mod & MODIFIER) {
                            if (!(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP)) {
                                SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
                            }
                            else {
                                SDL_SetWindowFullscreen(window, 0);
                            }
                            update_swap_interval();
                            update_viewport();
                            screen_manually_resized = true;
                        }
                        break;
                        
                    default:
                        /* Save states */
                        if (event.key.keysym.scancode >= SDL_SCANCODE_1 && event.key.keysym.scancode <= SDL_SCANCODE_0) {
                            if (event.key.keysym.mod & MODIFIER) {
                                command_parameter = (event.key.keysym.scancode - SDL_SCANCODE_1 + 1) % 10;
                                
                                if (event.key.keysym.mod & KMOD_SHIFT) {
                                    pending_command = GB_SDL_LOAD_STATE_COMMAND;
                                }
                                else {
                                    pending_command = GB_SDL_SAVE_STATE_COMMAND;
                                }
                            }
                            else if ((event.key.keysym.mod & KMOD_ALT) && event.key.keysym.scancode <= SDL_SCANCODE_4) {
                                GB_channel_t channel = event.key.keysym.scancode - SDL_SCANCODE_1;
                                bool state = !GB_is_channel_muted(gb, channel);
                                
                                GB_set_channel_muted(gb, channel, state);
                                
                                static char message[18];
                                sprintf(message, "Channel %d %smuted", channel + 1, state? "" : "un");
                                show_osd_text(message);
                            }
                        }
                        break;
                }
            case SDL_KEYUP: // Fallthrough
                if (event.key.keysym.scancode == configuration.keys[GB_CONF_KEYS_TURBO]) {
                    turbo_down = event.type == SDL_KEYDOWN;
                    GB_audio_clear_queue();
                    GB_set_turbo_mode(gb, turbo_down, turbo_down && rewind_down);
                    SDL_GL_SetSwapInterval(turbo_down? 0 : configuration.vsync_mode);
                }
                else if (event.key.keysym.scancode == configuration.keys_2[GB_CONF_KEYS2_REWIND]) {
                    rewind_down = event.type == SDL_KEYDOWN;
                    if (event.type == SDL_KEYUP) {
                        rewind_paused = false;
                    }
                    GB_set_turbo_mode(gb, turbo_down, turbo_down && rewind_down);
                    SDL_GL_SetSwapInterval(turbo_down? 0 : configuration.vsync_mode);
                }
                else if (event.key.keysym.scancode == configuration.keys_2[GB_CONF_KEYS2_UNDERCLOCK]) {
                    underclock_down = event.type == SDL_KEYDOWN;
                }
                else if (event.key.keysym.scancode == configuration.keys_2[GB_CONF_KEYS2_RAPID_A]) {
                    rapid_a = event.type == SDL_KEYDOWN;
                    rapid_a_count = 0;
                    GB_set_key_state(gb, GB_KEY_A, event.type == SDL_KEYDOWN);
                }
                else if (event.key.keysym.scancode == configuration.keys_2[GB_CONF_KEYS2_RAPID_B]) {
                    rapid_b = event.type == SDL_KEYDOWN;
                    rapid_b_count = 0;
                    GB_set_key_state(gb, GB_KEY_B, event.type == SDL_KEYDOWN);
                }
                else {
                    for (unsigned i = 0; i < GB_KEY_MAX; i++) {
                        if (event.key.keysym.scancode == configuration.keys[i]) {
                            if (i <= GB_KEY_DOWN) {
                                GB_set_use_faux_analog_inputs(gb, 0, false);
                            }
                            GB_set_key_state(gb, i, event.type == SDL_KEYDOWN);
                        }
                    }
                }
                break;
            default:
                break;
        }
    }
}

static uint32_t rgb_encode(GB_gameboy_t *gb, uint8_t r, uint8_t g, uint8_t b)
{
    return SDL_MapRGB(pixel_format, r, g, b);
}

static void vblank(GB_gameboy_t *gb, GB_vblank_type_t type)
{
    if (underclock_down && clock_mutliplier > 0.5) {
        clock_mutliplier -= 1.0/16;
        GB_set_clock_multiplier(gb, clock_mutliplier);
    }
    else if (!underclock_down && clock_mutliplier < 1.0) {
        clock_mutliplier += 1.0/16;
        GB_set_clock_multiplier(gb, clock_mutliplier);
    }
    
    if (rapid_a) {
        rapid_a_count++;
        GB_set_key_state(gb, GB_KEY_A, !(rapid_a_count & 2));
    }
    if (rapid_b) {
        rapid_b_count++;
        GB_set_key_state(gb, GB_KEY_B, !(rapid_b_count & 2));
    }
    
    if (turbo_down) {
        show_osd_text("Fast forward...");
    }
    else if (underclock_down) {
        show_osd_text("Slow motion...");
    }
    else if (rewind_down) {
        show_osd_text("Rewinding...");
    }
    
    if (pending_screenshot) {
        pending_screenshot = false;
        save_screenshot();
    }
    
    if (osd_countdown && configuration.osd) {
        if (osd_countdown != 1) {
            unsigned width = GB_get_screen_width(gb);
            unsigned height = GB_get_screen_height(gb);
            draw_text(active_pixel_buffer,
                      width, height, 8, height - 8 - osd_text_lines * 12, osd_text,
                      rgb_encode(gb, 255, 255, 255), rgb_encode(gb, 0, 0, 0),
                      true);
        }
        osd_countdown--;
    }
    if (type != GB_VBLANK_TYPE_REPEAT) {
        if (configuration.blending_mode) {
            render_texture(active_pixel_buffer, previous_pixel_buffer);
            uint32_t *temp = active_pixel_buffer;
            active_pixel_buffer = previous_pixel_buffer;
            previous_pixel_buffer = temp;
            GB_set_pixels_output(gb, active_pixel_buffer);
        }
        else {
            render_texture(active_pixel_buffer, NULL);
        }
    }
    do_rewind = rewind_down;
    
    battery_timer++;
    if (battery_timer == 15) {
        battery_timer = 0;
        
        if (battery_dirty && !GB_get_battery_dirty(gb)) {
            GB_save_battery(gb, battery_save_path_ptr);
        }
        
        battery_dirty = GB_get_battery_dirty(gb);
        GB_clear_battery_dirty(gb);
    }
    
    handle_events(gb);
}

static void rumble(GB_gameboy_t *gb, double amp)
{
    if (configuration.rumble_strength != 8) {
        double strength = configuration.rumble_strength / 8.0;
        amp = pow(amp, strength) * strength;
    }
    SDL_HapticRumblePlay(haptic, amp, 250);
}

static void debugger_interrupt(int ignore)
{
#ifndef _WIN32
    if (!GB_is_inited(&gb)) {
        exit(0);
    }
    if (GB_debugger_is_stopped(&gb)) {
        pending_command = GB_SDL_QUIT_COMMAND;
        console_line_ready(); // Force the debugger wait-loop to process the command
        return;
    }
#endif
    pending_command = GB_SDL_DEBUGGER_INTERRUPT_COMMAND;

}

#ifndef _WIN32
static void debugger_reset(int ignore)
{
    pending_command = GB_SDL_RESET_COMMAND;
}
#endif

static void gb_audio_callback(GB_gameboy_t *gb, GB_sample_t *sample)
{
    if (turbo_down) {
        static unsigned skip = 0;
        skip++;
        if (skip == GB_audio_get_frequency() / 8) {
            skip = 0;
        }
        if (configuration.turbo_cap) {
            if (skip > GB_audio_get_frequency() / 8 * 4 / configuration.turbo_cap) {
                return;
            }
        }
        else {

            if (skip > GB_audio_get_frequency() / 16) {
                return;
            }
        }
    }
    
    if (GB_audio_get_queue_length() > GB_audio_get_frequency() / 8) { // Maximum lag of 0.125s
        return;
    }
    
    if (configuration.volume != 100) {
        sample->left = sample->left * configuration.volume / 100;
        sample->right = sample->right * configuration.volume / 100;
    }
    
    GB_audio_queue_sample(sample);
    
}

#ifdef _WIN32
static BOOL windows_console_handler(DWORD signal)
{
    /*
     Hack: prevents process termination on console close
     https://twitter.com/yo_yo_yo_jbo/status/1904592584326218069
     Thanks JBO!
    */
    if (signal == CTRL_C_EVENT) {
        /* Only happens in no-csi mode */
        pending_command = GB_SDL_DEBUGGER_INTERRUPT_COMMAND;
        TerminateThread(GetCurrentThread(), 0);
    }
    
    pending_command = GB_SDL_HIDE_DEBUGGER_COMMAND;
    console_line_ready();
    TerminateThread(GetCurrentThread(), 0);
    return false;
}

static void initialize_windows_console(void)
{
    if (AllocConsole()) {
        SetConsoleTitle("SameBoy Debugger Console");
        freopen("CONIN$", "r", stdin);
        setvbuf(stdin, NULL, _IONBF, 0);
        freopen("CONOUT$", "w", stdout);
        setvbuf(stdout, NULL, _IONBF, 0);
        freopen("CONOUT$", "w", stderr);
        setvbuf(stderr, NULL, _IONBF, 0);
        
#ifndef GB_DISABLE_WEBSOCKET
        console_supported = CON_start(completer, &lines, &lines_lock, &lines_cond, &line_ready_callback, &add_entry);
#else
        console_supported = CON_start(completer);
#endif
        
        if (console_supported) {
            configure_console();
        }
        
        /* I would set a callback via SetConsoleCtrlHandler, but the function (CtrlRoutine) that
           eventually calls our callback takes a lock and  doesn't release it (as it expects the
           process to exit afterwards). The solution is to take a more violent approach and hook
           it instead. */
        
#if defined(__x86_64__) || defined(__i386__)
        uint8_t *patch_address = (void *)(GetProcAddress(GetModuleHandleA("KernelBase.dll"), "CtrlRoutine") ?:
                                          GetProcAddress(GetModuleHandleA("Kernel32.dll"), "CtrlRoutine"));
#else
        uint8_t *patch_address = NULL;
#endif
        if (!patch_address) {
            EnableMenuItem(GetSystemMenu(GetConsoleWindow(), false), SC_CLOSE, MF_BYCOMMAND | MF_DISABLED | MF_GRAYED);
        }
        else {
            DWORD old_protection;
            VirtualProtect(patch_address, 0x20, PAGE_READWRITE, &old_protection);
            if (sizeof(&windows_console_handler) == 8) {
                *(patch_address++) = 0x48; // movabs
            }
            *(patch_address++) = 0xb8; // mov
            (*(uintptr_t *)patch_address) = (uintptr_t)&windows_console_handler;
            patch_address += sizeof(&windows_console_handler);
            // jmp rax/eax
            *(patch_address++) = 0xff;
            *(patch_address++) = 0xe0;
            VirtualProtect(patch_address, 0x20, old_protection, &old_protection);
        }
    }
}

#endif
    
static bool doing_hot_swap = false;
static bool handle_pending_command(void)
{
    switch (pending_command) {
        case GB_SDL_LOAD_STATE_COMMAND:
        case GB_SDL_SAVE_STATE_COMMAND: {
            char save_path[strlen(filename) + 5];
            char save_extension[] = ".s0";
            save_extension[2] += command_parameter;
            replace_extension(filename, strlen(filename), save_path, save_extension);
            
            void *previous = start_capturing_logs();
            bool success;
            if (pending_command == GB_SDL_LOAD_STATE_COMMAND) {
                int result = GB_load_state(&gb, save_path);
                if (result == ENOENT) {
                    char save_extension[] = ".sn0";
                    save_extension[3] += command_parameter;
                    replace_extension(filename, strlen(filename), save_path, save_extension);
                    start_capturing_logs();
                    result = GB_load_state(&gb, save_path);
                }
                success = result == 0;
            }
            else {
                success = GB_save_state(&gb, save_path) == 0;
            }
            end_capturing_logs(true,
                               false,
                               success? SDL_MESSAGEBOX_INFORMATION : SDL_MESSAGEBOX_ERROR,
                               success? "Notice" : "Error",
                               previous);
            if (success) {
                show_osd_text(pending_command == GB_SDL_LOAD_STATE_COMMAND? "State loaded" : "State saved");
            }
            return false;
        }
    
        case GB_SDL_LOAD_STATE_FROM_FILE_COMMAND: {
            void *previous = start_capturing_logs();
            bool success = GB_load_state(&gb, dropped_state_file) == 0;
            end_capturing_logs(true,
                               false,
                               success? SDL_MESSAGEBOX_INFORMATION : SDL_MESSAGEBOX_ERROR,
                               success? "Notice" : "Error",
                               previous);
            SDL_free(dropped_state_file);
            if (success) {
                show_osd_text("State loaded");
            }
            return false;
        }
            
        case GB_SDL_NO_COMMAND:
            return false;
            
        case GB_SDL_CART_SWAP_COMMAND:
            doing_hot_swap = true;
        case GB_SDL_RESET_COMMAND:
        case GB_SDL_NEW_FILE_COMMAND:
            GB_save_battery(&gb, battery_save_path_ptr);
            return true;
            
        case GB_SDL_QUIT_COMMAND:
            GB_save_battery(&gb, battery_save_path_ptr);
            if (lws_thread) {
                int threadReturnValue;
                SDL_Thread* thread = lws_thread;
                lws_thread = NULL;
                lws_quit = true;
                SDL_WaitThread(thread, &threadReturnValue);
            }
            exit(0);
        case GB_SDL_DEBUGGER_INTERRUPT_COMMAND:
            if (!GB_is_inited(&gb)) exit(0);
            
#ifdef _WIN32
            initialize_windows_console();
#endif

            /* ^C twice to exit */
            if (GB_debugger_is_stopped(&gb)) {
#ifndef _WIN32
                GB_save_battery(&gb, battery_save_path_ptr);
                exit(0);
#else
                break;
#endif
            }
            if (console_supported) {
                CON_print("^C\n");
            }
#ifndef GB_DISABLE_WEBSOCKET
            GB_debugger_break(&gb, 0, GB_BREAK_OTHER, 0, 0);
#else
            GB_debugger_break(&gb);
#endif
            break;
#if _WIN32
        case GB_SDL_HIDE_DEBUGGER_COMMAND:
            HWND console_window = GetConsoleWindow();
            ShowWindow(console_window, SW_HIDE);
            FreeConsole();
            SDL_RaiseWindow(window);
            break;
#endif

    }
    return false;
}

static void load_boot_rom(GB_gameboy_t *gb, GB_boot_rom_t type)
{
    static const char *const names[] = {
        [GB_BOOT_ROM_DMG_0] = "dmg0_boot.bin",
        [GB_BOOT_ROM_DMG] = "dmg_boot.bin",
        [GB_BOOT_ROM_MGB] = "mgb_boot.bin",
        [GB_BOOT_ROM_SGB] = "sgb_boot.bin",
        [GB_BOOT_ROM_SGB2] = "sgb2_boot.bin",
        [GB_BOOT_ROM_CGB_0] = "cgb0_boot.bin",
        [GB_BOOT_ROM_CGB] = "cgb_boot.bin",
        [GB_BOOT_ROM_CGB_E] = "cgbE_boot.bin",
        [GB_BOOT_ROM_AGB_0] = "agb0_boot.bin",
        [GB_BOOT_ROM_AGB] = "agb_boot.bin",
    };
    bool use_built_in = true;
    if (configuration.bootrom_path[0]) {
        static char path[PATH_MAX + 1];
        snprintf(path, sizeof(path), "%s/%s", configuration.bootrom_path, names[type]);
        use_built_in = GB_load_boot_rom(gb, path);
    }
    if (use_built_in) {
        void *previous = start_capturing_logs();
        if (GB_load_boot_rom(gb, resource_path(names[type]))) {
            if (type == GB_BOOT_ROM_CGB_E) {
                end_capturing_logs(false, false, 0, NULL, previous);
                load_boot_rom(gb, GB_BOOT_ROM_CGB);
                return;
            }
            if (type == GB_BOOT_ROM_AGB_0) {
                end_capturing_logs(false, false, 0, NULL, previous);
                load_boot_rom(gb, GB_BOOT_ROM_AGB);
                return;
            }
        }
        end_capturing_logs(true, false, SDL_MESSAGEBOX_ERROR, "Error", previous);
    }
}

static bool is_path_writeable(const char *path)
{
    if (!access(path, W_OK)) return true;
    int fd = creat(path, 0644);
    if (fd == -1) return false;
    close(fd);
    unlink(path);
    return true;
}

static void debugger_reload_callback(GB_gameboy_t *gb)
{
    size_t path_length = strlen(filename);
    char extension[4] = {0,};
    if (path_length > 4) {
        if (filename[path_length - 4] == '.') {
            extension[0] = tolower((unsigned char)filename[path_length - 3]);
            extension[1] = tolower((unsigned char)filename[path_length - 2]);
            extension[2] = tolower((unsigned char)filename[path_length - 1]);
        }
    }
    if (strcmp(extension, "isx") == 0) {
        GB_load_isx(gb, filename);
    }
    else {
        GB_load_rom(gb, filename);
    }
    
    GB_load_battery(gb, battery_save_path_ptr);
    
    GB_debugger_clear_symbols(gb);
    GB_debugger_load_symbol_file(gb, resource_path("registers.sym"));
    
    char symbols_path[path_length + 5];
    replace_extension(filename, path_length, symbols_path, ".sym");
    GB_debugger_load_symbol_file(gb, symbols_path);
    
    GB_reset(gb);
}

static GB_model_t model_to_use(void)
{
    typeof(configuration.model) gui_model = configuration.model;
    if (gui_model == MODEL_AUTO) {
        uint8_t *rom = GB_get_direct_access(&gb, GB_DIRECT_ACCESS_ROM, NULL, NULL);
        if (!rom) {
            gui_model = MODEL_CGB;
        }
        else if (rom[0x143] & 0x80) { // Has CGB features
            gui_model = MODEL_CGB;
        }
        else if (rom[0x146] == 3) { // Has SGB features
            gui_model = MODEL_SGB;
        }
        else if (rom[0x14B] == 1) { // Nintendo-licensed (most likely has boot ROM palettes)
            gui_model = MODEL_CGB;
        }
        else if (rom[0x14B] == 0x33 &&
                 rom[0x144] == '0' &&
                 rom[0x145] == '1') { // Ditto
            gui_model = MODEL_CGB;
        }
        else {
            gui_model = MODEL_DMG;
        }
    }
    
    return (GB_model_t [])
    {
        [MODEL_DMG] = GB_MODEL_DMG_B,
        [MODEL_CGB] = GB_MODEL_CGB_0 + configuration.cgb_revision,
        [MODEL_AGB] = configuration.agb_revision,
        [MODEL_MGB] = GB_MODEL_MGB,
        [MODEL_SGB] = (GB_model_t [])
        {
            [SGB_NTSC] = GB_MODEL_SGB_NTSC,
            [SGB_PAL] = GB_MODEL_SGB_PAL,
            [SGB_2] = GB_MODEL_SGB2,
        }[configuration.sgb_revision],
    }[gui_model];
}

static void run(void)
{
    SDL_ShowCursor(SDL_DISABLE);
    GB_model_t model;
    pending_command = GB_SDL_NO_COMMAND;
restart:;
    model = model_to_use();
    bool should_resize = !screen_manually_resized;
    signed current_window_width, current_window_height;
    SDL_GetWindowSize(window, &current_window_width, &current_window_height);

    
    if (GB_is_inited(&gb)) {
        should_resize =
            current_window_width == GB_get_screen_width(&gb) * configuration.default_scale &&
            current_window_height == GB_get_screen_height(&gb) * configuration.default_scale;
        
        if (doing_hot_swap) {
            doing_hot_swap = false;
        }
        else {
            GB_switch_model_and_reset(&gb, model);
        }
    }
    else {
        GB_init(&gb, model);
        
#ifndef GB_DISABLE_WEBSOCKET
        GB_set_lws_interface(&gb, &lws);
#endif

        GB_set_boot_rom_load_callback(&gb, load_boot_rom);
        GB_set_vblank_callback(&gb, (GB_vblank_callback_t) vblank);
        GB_set_pixels_output(&gb, active_pixel_buffer);
        GB_set_rgb_encode_callback(&gb, rgb_encode);
        GB_set_rumble_callback(&gb, rumble);
        GB_set_rumble_mode(&gb, configuration.rumble_mode);
        GB_set_sample_rate(&gb, GB_audio_get_frequency());
        GB_set_color_correction_mode(&gb, configuration.color_correction_mode);
        GB_set_light_temperature(&gb, (configuration.color_temperature - 10.0) / 10.0);
        GB_set_interference_volume(&gb, configuration.interference_volume / 100.0);
        update_palette();
        if ((unsigned)configuration.border_mode <= GB_BORDER_ALWAYS) {
            GB_set_border_mode(&gb, configuration.border_mode);
        }
        GB_set_highpass_filter_mode(&gb, configuration.highpass_mode);
        GB_set_rewind_length(&gb, configuration.rewind_length);
        GB_set_rtc_mode(&gb, configuration.rtc_mode);
        GB_set_turbo_cap(&gb, configuration.turbo_cap / 4.0);
        GB_set_update_input_hint_callback(&gb, handle_events);
        GB_apu_set_sample_callback(&gb, gb_audio_callback);
        
        if (console_supported) {
            configure_console();
        }
        
        GB_debugger_set_reload_callback(&gb, debugger_reload_callback);
    }
    if (stop_on_start) {
        stop_on_start = false;
#ifndef GB_DISABLE_WEBSOCKET
        GB_debugger_break(&gb, 0, GB_BREAK_OTHER, 0, 0);
#else
        GB_debugger_break(&gb);
#endif
    }

    bool error = false;
    GB_debugger_clear_symbols(&gb);
    void *previous = start_capturing_logs();
    size_t path_length = strlen(filename);
    char extension[4] = {0,};
    if (path_length > 4) {
        if (filename[path_length - 4] == '.') {
            extension[0] = tolower((unsigned char)filename[path_length - 3]);
            extension[1] = tolower((unsigned char)filename[path_length - 2]);
            extension[2] = tolower((unsigned char)filename[path_length - 1]);
        }
    }
    if (strcmp(extension, "isx") == 0) {
        error = GB_load_isx(&gb, filename);
        /* Configure battery */
        char battery_save_path[path_length + 5]; /* At the worst case, size is strlen(path) + 4 bytes for .sav + NULL */
        replace_extension(filename, path_length, battery_save_path, ".ram");
        battery_save_path_ptr = battery_save_path;
        GB_load_battery(&gb, battery_save_path);
    }
    else {
        GB_load_rom(&gb, filename);
    }
    GB_model_t updated_model = model_to_use(); // Could change after loading ROM with auto setting
    if (model != updated_model) {
        model = updated_model;
        GB_switch_model_and_reset(&gb, model);
    }
    
    if (should_resize) {
        signed width = GB_get_screen_width(&gb) * configuration.default_scale;
        signed height = GB_get_screen_height(&gb) * configuration.default_scale;
        signed x, y;
        SDL_GetWindowPosition(window, &x, &y);
        SDL_SetWindowSize(window, width, height);
        SDL_SetWindowPosition(window, x - (width - current_window_width) / 2, y - (height - current_window_height) / 2);
    }
    
    /* Configure battery */
    char battery_save_path[path_length + 5]; /* At the worst case, size is strlen(path) + 4 bytes for .sav + NULL */
    replace_extension(filename, path_length, battery_save_path, ".sav");
    battery_save_path_ptr = battery_save_path;
    GB_load_battery(&gb, battery_save_path);
    if (GB_save_battery_size(&gb)) {
        if (!is_path_writeable(battery_save_path)) {
            GB_log(&gb, "The save path for this ROM is not writeable, progress will not be saved.\n");
        }
    }
    
    char cheat_path[path_length + 5];
    replace_extension(filename, path_length, cheat_path, ".cht");
    // Remove all cheats before loading, so they're cleared even if loading fails.
    GB_remove_all_cheats(&gb);
    GB_load_cheats(&gb, cheat_path, false);
    
    end_capturing_logs(true, error, SDL_MESSAGEBOX_WARNING, "Warning", previous);
    
    static char start_text[64];
    static char title[17];
    GB_get_rom_title(&gb, title);
    sprintf(start_text, "SameBoy v" GB_VERSION "\n%s\n%08X", title, GB_get_rom_crc32(&gb));
    show_osd_text(start_text);

    /* Configure symbols */
    GB_debugger_load_symbol_file(&gb, resource_path("registers.sym"));
    
    char symbols_path[path_length + 5];
    replace_extension(filename, path_length, symbols_path, ".sym");
    GB_debugger_load_symbol_file(&gb, symbols_path);
        
    screen_size_changed(false);

    /* Run emulation */
    while (true) {
        if (paused || rewind_paused) {
            SDL_WaitEvent(NULL);

            handle_events(&gb);
        }
        else {
            if (do_rewind) {
                GB_rewind_pop(&gb);
                if (turbo_down) {
                    GB_rewind_pop(&gb);
                }
                if (!GB_rewind_pop(&gb)) {
                    rewind_paused = true;
                }
                do_rewind = false;
            }
            GB_run(&gb);
        }
        
        /* These commands can't run in the handle_event function, because they're not safe in a vblank context. */
        if (handle_pending_command()) {
            pending_command = GB_SDL_NO_COMMAND;
            goto restart;
        }
        pending_command = GB_SDL_NO_COMMAND;
    }
}

static char prefs_path[PATH_MAX + 1] = {0, };

static void save_configuration(void)
{
    FILE *prefs_file = fopen(prefs_path, "wb");
    if (prefs_file) {
        fwrite(&configuration, 1, sizeof(configuration), prefs_file);
        fclose(prefs_file);
    }
}

static void stop_recording(void)
{
    GB_stop_audio_recording(&gb);
}

static bool get_arg_flag(const char *flag, int *argc, char **argv)
{
    for (unsigned i = 1; i < *argc; i++) {
        if (strcmp(argv[i], flag) == 0) {
            (*argc)--;
            argv[i] = argv[*argc];
            return true;
        }
    }
    return false;
}

static const char *get_arg_option(const char *option, int *argc, char **argv)
{
    for (unsigned i = 1; i < *argc - 1; i++) {
        if (strcmp(argv[i], option) == 0) {
            const char *ret = argv[i + 1];
            memmove(argv + i, argv + i + 2, (*argc - i - 2) * sizeof(argv[0]));
            (*argc) -= 2;
            return ret;
        }
    }
    return NULL;
}

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
static void enable_smooth_scrolling(void)
{
    CFPreferencesSetAppValue(CFSTR("AppleMomentumScrollSupported"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
}
#endif

static void handle_model_option(const char *model_string)
{
    static const struct {
        const char *name;
        GB_model_t model;
        const char *description;
    } name_to_model[] = {
        {"auto", -1, "Pick automatically"},
        {"dmg-b", GB_MODEL_DMG_B, "Game Boy, DMG-CPU B"},
        {"dmg", GB_MODEL_DMG_B, "Alias of dmg-b"},
        {"sgb-ntsc", GB_MODEL_SGB_NTSC, "Super Game Boy (NTSC)"},
        {"sgb-pal", GB_MODEL_SGB_PAL, "Super Game Boy (PAL)"},
        {"sgb2", GB_MODEL_SGB2, "Super Game Boy 2"},
        {"sgb", GB_MODEL_SGB, "Alias of sgb-ntsc"},
        {"mgb", GB_MODEL_MGB, "Game Boy Pocket/Light"},
        {"cgb-0", GB_MODEL_CGB_0, "Game Boy Color, CPU CGB"},
        {"cgb-a", GB_MODEL_CGB_A, "Game Boy Color, CPU CGB A"},
        {"cgb-b", GB_MODEL_CGB_B, "Game Boy Color, CPU CGB B"},
        {"cgb-c", GB_MODEL_CGB_C, "Game Boy Color, CPU CGB C"},
        {"cgb-d", GB_MODEL_CGB_D, "Game Boy Color, CPU CGB D"},
        {"cgb-e", GB_MODEL_CGB_E, "Game Boy Color, CPU CGB E"},
        {"cgb", GB_MODEL_CGB_E, "Alias of cgb-e"},
        {"agb-a", GB_MODEL_AGB_A, "Game Boy Advance, CPU AGB A"},
        {"agb", GB_MODEL_AGB_A, "Alias of agb-a"},
        {"gbp-a", GB_MODEL_GBP_A, "Game Boy Player, CPU AGB A"},
        {"gbp", GB_MODEL_GBP_A, "Alias of gbp-a"},
    };
    
    GB_model_t model = -1;
    for (unsigned i = 0; i < sizeof(name_to_model) / sizeof(name_to_model[0]); i++) {
        if (strcmp(model_string, name_to_model[i].name) == 0) {
            model = name_to_model[i].model;
            break;
        }
    }
    if (model == -1) {
        fprintf(stderr, "'%s' is not a valid model. Valid options are:\n", model_string);
        for (unsigned i = 0; i < sizeof(name_to_model) / sizeof(name_to_model[0]); i++) {
            fprintf(stderr, "%s - %s\n", name_to_model[i].name, name_to_model[i].description);
        }
        exit(1);
    }
    
    switch (model) {
        case GB_MODEL_DMG_B:
            configuration.model = MODEL_DMG;
            break;
        case GB_MODEL_SGB_NTSC:
            configuration.model = MODEL_SGB;
            configuration.sgb_revision = SGB_NTSC;
            break;
        case GB_MODEL_SGB_PAL:
            configuration.model = MODEL_SGB;
            configuration.sgb_revision = SGB_PAL;
            break;
        case GB_MODEL_SGB2:
            configuration.model = MODEL_SGB;
            configuration.sgb_revision = SGB_2;
            break;
        case GB_MODEL_MGB:
            configuration.model = MODEL_MGB;
            break;
        case GB_MODEL_CGB_0:
        case GB_MODEL_CGB_A:
        case GB_MODEL_CGB_B:
        case GB_MODEL_CGB_C:
        case GB_MODEL_CGB_D:
        case GB_MODEL_CGB_E:
            configuration.model = MODEL_CGB;
            configuration.cgb_revision = model - GB_MODEL_CGB_0;
            break;
        case GB_MODEL_AGB_A:
        case GB_MODEL_GBP_A:
            configuration.model = MODEL_AGB;
            configuration.agb_revision = model;
            break;
            
        default:
            configuration.model = MODEL_AUTO;
            break;
    }
}

#ifdef _WIN32
/* raise is buggy and for some reason not always go through our signal handler, so
   let's just place the implementation with a direct call to debugger_interrupt. */
int raise(int signal)
{
    debugger_interrupt(signal);
    return 0;
}
#endif

#ifndef GB_DISABLE_WEBSOCKET
struct Event_Test_Data_s {
    char value[1024];
};

typedef struct Event_Test_Data_s Event_Test_Data_t;

struct Event_Load_Rom_Data_s {
    char path[1024];
};

typedef struct Event_Load_Rom_Data_s Event_Load_Rom_Data_t;

struct Event_Hard_Reset_Data_s {
};

typedef struct Event_Hard_Reset_Data_s Event_Hard_Reset_Data_t;

struct Event_Hard_Pause_Data_s {
};

typedef struct Event_Hard_Pause_Data_s Event_Hard_Pause_Data_t;

struct Event_Debug_Continue_Data_s {
};

typedef struct Event_Debug_Continue_Data_s Event_Debug_Continue_Data_t;

struct Event_Debug_Break_Data_s {
};

typedef struct Event_Debug_Break_Data_s Event_Debug_Break_Data_t;

struct Event_Set_Memory_Breakpoint_Data_s {
    unsigned char from_bank;
    bool has_from_bank;
    unsigned char to_bank;
    bool has_to_bank;
    unsigned short from_address;
    unsigned short to_address;
    bool has_to;
    bool inclusive;
    unsigned char break_type;
};

typedef struct Event_Set_Memory_Breakpoint_Data_s Event_Set_Memory_Breakpoint_Data_t;

struct Event_Get_Register_Value_Data_s {
    unsigned char reg[3];
};

typedef struct Event_Get_Register_Value_Data_s Event_Get_Register_Value_Data_t;

struct Event_Set_Register_Value_Data_s {
    unsigned char reg[3];
    uint16_t value;
};

typedef struct Event_Set_Register_Value_Data_s Event_Set_Register_Value_Data_t;

struct Event_Set_Memory_Data_s {
    unsigned short address;
    unsigned char bank;
    bool has_bank;
    uint16_t value;
};

typedef struct Event_Set_Memory_Data_s Event_Set_Memory_Data_t;

struct Event_Get_Memory_Data_s {
    unsigned short address;
    unsigned char bank;
    bool has_bank;
};

typedef struct Event_Get_Memory_Data_s Event_Get_Memory_Data_t;

union EventData_u {
    Event_Test_Data_t test;
    Event_Load_Rom_Data_t load_rom;
    Event_Hard_Reset_Data_t hard_reset;
    Event_Hard_Pause_Data_t hard_pause;
    Event_Debug_Continue_Data_t debug_continue;
    Event_Debug_Break_Data_t debug_break;
    Event_Set_Memory_Breakpoint_Data_t set_memory_breakpoint;
    Event_Get_Register_Value_Data_t get_register_value;
    Event_Set_Register_Value_Data_t set_register_value;
    Event_Set_Memory_Data_t set_memory;
    Event_Get_Memory_Data_t get_memory;
};

typedef union EventData_u EventData_t;

struct EventLookup_s {
    char *event_id;
    bool (*validate_fn)(LWS_interface_t* lws, cJSON *json);
    bool (*parse_fn)(LWS_interface_t* lws, cJSON* json, EventData_t*obj_out);
    void (*debug_print_fn)(LWS_interface_t* lws, EventData_t* obj);
    bool (*execute_fn)(LWS_interface_t* lws, EventData_t* obj);
};

typedef struct EventLookup_s EventLookup_t;

#define PROP_INVALID_NULL (1 << 0)
#define PROP_BOOL (1 << 1)
#define PROP_STRING (1 << 2)
#define PROP_NUMBER (1 << 3)
#define PROP_ARRAY (1 << 4)
#define PROP_OBJECT (1 << 5)
#define PROP_RAW (1 << 6)

struct User_Event_Json_Expected_Input_s;
typedef struct User_Event_Json_Expected_Input_s User_Event_Json_Expected_Input_t;

struct User_Event_Json_Input_s;
typedef struct User_Event_Json_Input_s User_Event_Json_Input_t;

struct User_Event_Json_Expected_Input_s {
    const User_Event_Json_Expected_Input_t** children;
    const char* property_name;
    const bool mandatory;
    const unsigned char expected_prop_type;
    const unsigned char expected_array_member_types;
};

struct User_Event_Json_Input_s {
    const User_Event_Json_Expected_Input_t* expected;
    User_Event_Json_Input_t** children;
    bool found;
    unsigned char prop_type;
    unsigned char array_member_types;
    cJSON* prop_json;
};

static bool validate_lws_user_event_generic(const char* user_data_type, cJSON* json, const User_Event_Json_Expected_Input_t** expected_state, User_Event_Json_Input_t** input_state);

static void lower_string(char* str) {
    for (char* p = str; *p; ++p)
        *p = tolower(*p);
}

static bool validate_lws_user_event_generic(const char * user_data_type, cJSON* json, const User_Event_Json_Expected_Input_t** expected_state, User_Event_Json_Input_t** input_state)
{
    if (json != NULL && expected_state && input_state)
    {
        const User_Event_Json_Expected_Input_t** expected;
        User_Event_Json_Input_t** input;
        cJSON* child;
        char* property_name;
        cJSON_ObjectPropertiesForEach(child, json, property_name)
        {
            bool found = false;
            for (expected = expected_state, input = input_state; *expected != NULL && *input != NULL; expected++, input++)
            {
                if (strcasecmp((*expected)->property_name, property_name) == 0)
                {
                    found = true;
                    (*input)->found = true;
                    (*input)->prop_json = child;
                    (*input)->prop_type = 0;

                    if (cJSON_IsInvalid(child) || cJSON_IsNull(child)) {
                        (*input)->prop_type |= PROP_INVALID_NULL;
                    }
                    if (cJSON_IsFalse(child) || cJSON_IsTrue(child) || cJSON_IsBool(child)) {
                        (*input)->prop_type |= PROP_BOOL;
                    }
                    if (cJSON_IsNumber(child)) {
                        (*input)->prop_type |= PROP_NUMBER;
                    }
                    if (cJSON_IsString(child)) {
                        (*input)->prop_type |= PROP_STRING;
                    }
                    if (cJSON_IsArray(child)) {
                        (*input)->prop_type |= PROP_ARRAY;
                    }
                    if (cJSON_IsObject(child)) {
                        (*input)->prop_type |= PROP_OBJECT;
                    }
                    if (cJSON_IsRaw(child)) {
                        (*input)->prop_type |= PROP_RAW;
                    }
                    break;
                }
            }
            if (!found)
            {
                fprintf(stderr, "[SDL] unexpected user %s property: %s\n", user_data_type, property_name);
                return false;
            }
        }
        for (expected = expected_state, input = input_state; *expected != NULL && *input != NULL; expected++, input++)
        {
            if ((*expected)->mandatory)
            {
                if ((*input)->found == false)
                {
                    fprintf(stderr, "[SDL] missing user %s property: %s\n", user_data_type, (*expected)->property_name);
                    return false;
                }
            }
            if ((((*expected)->expected_prop_type) | ((*input)->prop_type)) == 0)
            {
                fprintf(stderr, "[SDL] invalid user %s property: %s\n", user_data_type, (*expected)->property_name);
                return false;
            }
        }
        for (expected = expected_state, input = input_state; *expected != NULL && *input != NULL; expected++, input++)
        {
            if ((*input)->prop_json && (*expected)->children != NULL && (*input)->children != NULL)
            {
                if (!validate_lws_user_event_generic(user_data_type, (*input)->prop_json, (*expected)->children, (*input)->children))
                {
                    return false;
                }
            }
            if ((*input)->prop_json && ((*input)->prop_type & PROP_ARRAY) != 0) {
                cJSON_ArrayForEach(child, (*input)->prop_json)
                {
                    unsigned char prop_type = 0;
                    if (cJSON_IsInvalid(child) || cJSON_IsNull(child)) {
                        prop_type |= PROP_INVALID_NULL;
                    }
                    if (cJSON_IsFalse(child) || cJSON_IsTrue(child) || cJSON_IsBool(child)) {
                        prop_type |= PROP_BOOL;
                    }
                    if (cJSON_IsNumber(child)) {
                        prop_type |= PROP_NUMBER;
                    }
                    if (cJSON_IsString(child)) {
                        prop_type |= PROP_STRING;
                    }
                    if (cJSON_IsArray(child)) {
                        prop_type |= PROP_ARRAY;
                    }
                    if (cJSON_IsObject(child)) {
                        prop_type |= PROP_OBJECT;
                    }
                    if (cJSON_IsRaw(child)) {
                        prop_type |= PROP_RAW;
                    }
                    if ((prop_type & (*expected)->expected_array_member_types) == 0)
                    {
                        fprintf(stderr, "[SDL] invalid user %s array property: %s\n", user_data_type, (*expected)->property_name);
                        return false;
                    }
                }
            }
        }

        return true;
    }
    return false;
}

static bool validate_lws_user_test_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "value",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
        &expected_0,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t input_1 = {
        &expected_1,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        NULL,
    };

    return validate_lws_user_event_generic("test", json, expected, input);
}

static bool parse_lws_user_test_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (obj_out) {
        cJSON* value_obj = cJSON_GetObjectItemCaseSensitive(json, "value");
        if (value_obj) {
            char* value;
            char num_value[1024] = { '\0' };
            if (cJSON_IsString(value_obj))
                value = cJSON_GetStringValue(value_obj);
            else
            {
                snprintf(num_value, sizeof num_value / sizeof(char) - 1, "%lf", cJSON_GetNumberValue(value_obj));
                value = num_value;
            }
            if (strlen(value) < sizeof obj_out->test.value / sizeof(char)) {
                memset(obj_out->test.value, '\0', sizeof obj_out->test.value);
                strncpy(obj_out->test.value, value, sizeof obj_out->test.value / sizeof(char) - 1);

                return true;
            }
            else {
                fprintf(stderr, "[SDL] user data value is too long: \"%s\"\n", value);
            }
        }
        else {
            fprintf(stderr, "[SDL] user data value field can't be read\n");
        }
    }
    return false;
}

static void debug_print_lws_user_test_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] test event received: %s\n", obj->test.value);
}

static bool execute_lws_user_test_event(LWS_interface_t* lws, EventData_t* obj)
{
    return false;
}

static bool validate_lws_user_load_rom_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "path",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
        &expected_0,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t input_1 = {
        &expected_1,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        NULL,
    };

    return validate_lws_user_event_generic("load_rom", json, expected, input);
}

static bool parse_lws_user_load_rom_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (obj_out) {
        cJSON* path_obj = cJSON_GetObjectItemCaseSensitive(json, "path");

        if (path_obj) {
            char* path = cJSON_GetStringValue(path_obj);
            if (strlen(path) < sizeof obj_out->load_rom.path / sizeof(char)) {
                SDL_RWops* rw = SDL_RWFromFile(path, "rb");

                if (rw != NULL) {
                    SDL_RWclose(rw);

                    memset(obj_out->load_rom.path, '\0', sizeof obj_out->load_rom.path);
                    strncpy(obj_out->load_rom.path, path, sizeof obj_out->load_rom.path / sizeof(char) - 1);
                    return true;
                }
                else {
                    fprintf(stderr, "[SDL] load_rom path provided doesn't exist, or can't be read: %s\n", path);
                }
            }
            else {
                fprintf(stderr, "[SDL] load_rom path provided is too long: %s\n", path);
            }
        }
        else {
            fprintf(stderr, "[SDL] can't load path from json for load_rom event\n");
        }
    }
    return false;
}

static void debug_print_lws_user_load_rom_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] load_rom event received: %s\n", obj->load_rom.path);
}

static bool execute_lws_user_load_rom_event(LWS_interface_t* lws, EventData_t* obj)
{
    // Check if a file exists using SDL2
    if (obj) {
        SDL_Event event;

        SDL_zero(event);
        event.type = SDL_DROPFILE;
        event.drop.windowID = SDL_GetWindowID(window);
        event.drop.file = SDL_strdup(obj->load_rom.path);
        SDL_PushEvent(&event);

        return true;
    }
    return false;
}

static bool validate_lws_user_hard_reset_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
        &expected_0,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t* input[] = {
        &input_0,
        NULL,
    };

    return validate_lws_user_event_generic("hard_reset", json, expected, input);
}

static bool parse_lws_user_hard_reset_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (obj_out) {
        return true;
    }
    return false;
}

static void debug_print_lws_user_hard_reset_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] hard_reset event received\n");
}

static bool execute_lws_user_hard_reset_event(LWS_interface_t* lws, EventData_t* obj)
{
    pending_command = GB_SDL_RESET_COMMAND;
    return true;
}

static bool validate_lws_user_hard_pause_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
        &expected_0,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t* input[] = {
        &input_0,
        NULL,
    };

    return validate_lws_user_event_generic("hard_pause", json, expected, input);
}

static bool parse_lws_user_hard_pause_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (obj_out) {
        return true;
    }
    return false;
}

static void debug_print_lws_user_hard_pause_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] hard_pause event received\n");
}

static bool execute_lws_user_hard_pause_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            paused = !paused;
            if (paused) {
                GB_save_battery(gb, battery_save_path_ptr);
            }
            return true;
        }
    }
    return false;
}

static bool validate_lws_user_debug_continue_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
        &expected_0,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t* input[] = {
        &input_0,
        NULL,
    };

    return validate_lws_user_event_generic("debug_continue", json, expected, input);
}

static bool parse_lws_user_debug_continue_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (obj_out) {
        return true;
    }
    return false;
}

static void debug_print_lws_user_debug_continue_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] debug_continue event received\n");
}

static bool execute_lws_user_debug_continue_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        if (lines_lock && lines_cond)
        {
            pthread_mutex_lock(lines_lock);
            add_entry(lines, "continue");
            pthread_cond_signal(lines_cond);
            pthread_mutex_unlock(lines_lock);
            if (line_ready_callback) {
                line_ready_callback();
            }

            return true;
        }
    }
    return false;
}

static bool validate_lws_user_debug_break_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
        &expected_0,
        NULL,
        false,
        0,
        0,
        NULL,
    };
    User_Event_Json_Input_t* input[] = {
        &input_0,
        NULL,
    };

    return validate_lws_user_event_generic("debug_break", json, expected, input);
}

static bool parse_lws_user_debug_break_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (obj_out) {
        return true;
    }
    return false;
}

static void debug_print_lws_user_debug_break_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] debug_break event received\n");
}

static bool execute_lws_user_debug_break_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            GB_debugger_break(gb, 0, GB_BREAK_OTHER, 0, 0);

            return true;
        }
    }
    return false;
}

static bool validate_lws_user_set_memory_breakpoint_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1_0 = {
            NULL,
            "bank",
            false,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1_1 = {
            NULL,
            "address",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected_1_children[] = {
        &expected_1_0,
        &expected_1_1,
        NULL
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            expected_1_children,
            "from",
            true,
            PROP_OBJECT,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_2_0 = {
            NULL,
            "bank",
            false,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_2_1 = {
            NULL,
            "address",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t* expected_2_children[] = {
        &expected_2_0,
        &expected_2_1,
        NULL
    };
    static const User_Event_Json_Expected_Input_t expected_2 = {
            expected_2_children,
            "to",
            false,
            PROP_OBJECT,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_3 = {
            NULL,
            "inclusive",
            false,
            PROP_BOOL,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_4 = {
            NULL,
            "break_type",
            false,
            PROP_STRING | PROP_ARRAY,
            PROP_STRING,
    };

    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        &expected_2,
        &expected_3,
        &expected_4,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
            &expected_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1_0 = {
            &expected_1_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1_1 = {
            &expected_1_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t* input_1_children[] = {
        &input_1_0,
        &input_1_1,
        NULL
    };
    User_Event_Json_Input_t input_1 = {
            &expected_1,
            input_1_children,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_2_0 = {
            &expected_2_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_2_1 = {
            &expected_2_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t* input_2_children[] = {
        &input_2_0,
        &input_2_1,
        NULL
    };
    User_Event_Json_Input_t input_2 = {
            &expected_2,
            input_2_children,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_3 = {
            &expected_3,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_4 = {
            &expected_4,
            NULL,
            false,
            0,
            0,
            NULL,
    };

    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        &input_2,
        &input_3,
        &input_4,
        NULL,
    };

    return validate_lws_user_event_generic("set_memory_breakpoint", json, expected, input);
}

static bool parse_lws_user_set_memory_breakpoint_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (json != NULL && obj_out != NULL) {
        cJSON *from = cJSON_GetObjectItem(json, "from");
        cJSON* to = cJSON_GetObjectItem(json, "to");
        cJSON* inclusive = cJSON_GetObjectItem(json, "inclusive");
        cJSON* break_type = cJSON_GetObjectItem(json, "break_type");

        memset(&obj_out->set_memory_breakpoint, '\0', sizeof obj_out->set_memory_breakpoint);
        if (from != NULL)
        {
            cJSON* bank = cJSON_GetObjectItem(from, "bank");
            cJSON* address = cJSON_GetObjectItem(from, "address");
            
            if (bank != NULL) {
                obj_out->set_memory_breakpoint.has_from_bank = true;
                if (cJSON_IsNumber(bank))
                {
                    double bank_number = cJSON_GetNumberValue(bank);
                    obj_out->set_memory_breakpoint.from_bank = (unsigned char)lround(bank_number);
                }
                else
                {
                    char* bank_number_str = cJSON_GetStringValue(bank);
                    lower_string(bank_number_str);
                    if(strncmp(bank_number_str, "0x", 2)) {
                        unsigned long long int bank_number = 0;
                        sscanf(bank_number_str, "0x%llx", &bank_number);
                        obj_out->set_memory_breakpoint.from_bank = (unsigned char)(bank_number & 0xFFULL);
                    }
                    else {
                        double bank_number = 0;
                        sscanf(bank_number_str, "%lf", &bank_number);
                        obj_out->set_memory_breakpoint.from_bank = (unsigned char)lround(bank_number);
                    }
                }
            }
            if (cJSON_IsNumber(address))
            {
                double address_number = cJSON_GetNumberValue(address);
                obj_out->set_memory_breakpoint.from_address = (unsigned short)lround(address_number);
            }
            else
            {
                char* address_nummber_str = cJSON_GetStringValue(address);
                lower_string(address_nummber_str);
                if (strncmp(address_nummber_str, "0x", 2)) {
                    unsigned long long int address_number = 0;
                    sscanf(address_nummber_str, "0x%llx", &address_number);
                    obj_out->set_memory_breakpoint.from_address = (unsigned short)(address_number & 0xFFFFULL);
                }
                else {
                    double address_number = 0;
                    sscanf(address_nummber_str, "%lf", &address_number);
                    obj_out->set_memory_breakpoint.from_address = (unsigned short)lround(address_number);
                }
            }
        }

        if (to != NULL) {
            cJSON* bank = cJSON_GetObjectItem(to, "bank");
            cJSON* address = cJSON_GetObjectItem(to, "address");

            obj_out->set_memory_breakpoint.has_to = true;
            if (bank != NULL) {
                obj_out->set_memory_breakpoint.has_to_bank = true;
                if (cJSON_IsNumber(bank))
                {
                    double bank_number = cJSON_GetNumberValue(bank);
                    obj_out->set_memory_breakpoint.to_bank = (unsigned char)lround(bank_number);
                }
                else
                {
                    char* bank_number_str = cJSON_GetStringValue(bank);
                    lower_string(bank_number_str);
                    if (strncmp(bank_number_str, "0x", 2)) {
                        unsigned long long int bank_number = 0;
                        sscanf(bank_number_str, "0x%llx", &bank_number);
                        obj_out->set_memory_breakpoint.to_bank = (unsigned char)(bank_number & 0xFFULL);
                    }
                    else {
                        double bank_number = 0;
                        sscanf(bank_number_str, "%lf", &bank_number);
                        obj_out->set_memory_breakpoint.to_bank = (unsigned char)lround(bank_number);
                    }
                }
            }
            if (cJSON_IsNumber(address))
            {
                double address_number = cJSON_GetNumberValue(address);
                obj_out->set_memory_breakpoint.to_address = (unsigned short)lround(address_number);
            }
            else
            {
                char* address_nummber_str = cJSON_GetStringValue(address);
                lower_string(address_nummber_str);
                if (strncmp(address_nummber_str, "0x", 2)) {
                    unsigned long long int address_number = 0;
                    sscanf(address_nummber_str, "0x%llx", &address_number);
                    obj_out->set_memory_breakpoint.to_address = (unsigned short)(address_number & 0xFFFFULL);
                }
                else {
                    double address_number = 0;
                    sscanf(address_nummber_str, "%lf", &address_number);
                    obj_out->set_memory_breakpoint.to_address = (unsigned short)lround(address_number);
                }
            }
        }

        if (inclusive != NULL) {
            if (cJSON_IsTrue(inclusive)) {
                obj_out->set_memory_breakpoint.inclusive = true;
            }
            else {
                obj_out->set_memory_breakpoint.inclusive = false;
            }
        }

        if (break_type != NULL) {
            obj_out->set_memory_breakpoint.break_type = 0;
            if (cJSON_IsString(break_type)) {
                char* break_type_str = cJSON_GetStringValue(break_type);

                if (stricmp(break_type_str, "read") == 0) {
                    obj_out->set_memory_breakpoint.break_type |= GB_BREAK_READ;
                }
                else if (stricmp(break_type_str, "write") == 0) {
                    obj_out->set_memory_breakpoint.break_type |= GB_BREAK_WRITE;
                }
                else if (stricmp(break_type_str, "execute") == 0) {
                    obj_out->set_memory_breakpoint.break_type |= GB_BREAK_EXECUTE;
                }
                else {
                    fprintf(stderr, "[SDL] set_memory_breakpoint unexpected break type received: %s\n", break_type_str);
                    return false;
                }
            }
            else {
                cJSON* child;

                cJSON_ArrayForEach(child, break_type)
                {
                    char* break_type_str = cJSON_GetStringValue(child);

                    if (stricmp(break_type_str, "read") == 0) {
                        obj_out->set_memory_breakpoint.break_type |= GB_BREAK_READ;
                    }
                    else if (stricmp(break_type_str, "write") == 0) {
                        obj_out->set_memory_breakpoint.break_type |= GB_BREAK_WRITE;
                    }
                    else if (stricmp(break_type_str, "execute") == 0) {
                        obj_out->set_memory_breakpoint.break_type |= GB_BREAK_EXECUTE;
                    }
                    else {
                        fprintf(stderr, "[SDL] set_memory_breakpoint unexpected break type received: %s\n", break_type_str);
                        return false;
                    }
                }
            }
        }
        return true;
    }
    return false;
}

static void debug_print_lws_user_set_memory_breakpoint_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] set_memory_breakpoint event received: ");

    if ((obj->set_memory_breakpoint.break_type & (GB_BREAK_READ | GB_BREAK_WRITE)) != 0)
    {
        if ((obj->set_memory_breakpoint.break_type & (GB_BREAK_READ | GB_BREAK_WRITE)) == (GB_BREAK_READ | GB_BREAK_WRITE)) {
            fprintf(stderr, "watch/rw ");
        }
        else if ((obj->set_memory_breakpoint.break_type & GB_BREAK_READ) == GB_BREAK_READ) {
            fprintf(stderr, "watch/r ");
        }
        else {
            fprintf(stderr, "watch/w ");
        }
        if (obj->set_memory_breakpoint.has_from_bank) {
            fprintf(stderr, "$%02hx:", ((unsigned short)(obj->set_memory_breakpoint.from_bank) & 0xff));
        }
        fprintf(stderr, "$%04hx", obj->set_memory_breakpoint.from_address);
        if (obj->set_memory_breakpoint.has_to) {
            fprintf(stderr, " to ");
            if (obj->set_memory_breakpoint.has_to_bank) {
                fprintf(stderr, "$%02hx:", obj->set_memory_breakpoint.to_bank);
            }
            fprintf(stderr, "$%04hx", obj->set_memory_breakpoint.to_address);
        }
        if (obj->set_memory_breakpoint.inclusive) {
            fprintf(stderr, " inclusive");
        }
        fprintf(stderr, "\n");
    }

    if ((obj->set_memory_breakpoint.break_type & GB_BREAK_EXECUTE) == GB_BREAK_EXECUTE)
    {
        fprintf(stderr, "breakpoint ");
        if (obj->set_memory_breakpoint.has_from_bank) {
            fprintf(stderr, "$%02hx:", ((unsigned short)(obj->set_memory_breakpoint.from_bank) & 0xff));
        }
        fprintf(stderr, "$%04hx", obj->set_memory_breakpoint.from_address);
        if (obj->set_memory_breakpoint.has_to) {
            fprintf(stderr, " to ");
            if (obj->set_memory_breakpoint.has_to_bank) {
                fprintf(stderr, "$%02hx:", obj->set_memory_breakpoint.to_bank);
            }
            fprintf(stderr, "$%04hx", obj->set_memory_breakpoint.to_address);
        }
        if (obj->set_memory_breakpoint.inclusive) {
            fprintf(stderr, " inclusive");
        }
        fprintf(stderr, "\n");
    }
}

static bool execute_lws_user_set_memory_breakpoint_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            if ((obj->set_memory_breakpoint.break_type & (GB_BREAK_READ | GB_BREAK_WRITE)) != 0)
            {
                char break_command[1024] = { '\0' };
                int off = 0;
                if ((obj->set_memory_breakpoint.break_type & (GB_BREAK_READ | GB_BREAK_WRITE)) == (GB_BREAK_READ | GB_BREAK_WRITE)) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "watch/rw ");
                }
                else if ((obj->set_memory_breakpoint.break_type & GB_BREAK_READ) == GB_BREAK_READ) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "watch/r ");
                }
                else {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "watch/w ");
                }
                if (obj->set_memory_breakpoint.has_from_bank) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%02hx:", ((unsigned short)(obj->set_memory_breakpoint.from_bank) & 0xff));
                }
                off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%04hx", obj->set_memory_breakpoint.from_address);
                if (obj->set_memory_breakpoint.has_to) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, " to ");
                    if (obj->set_memory_breakpoint.has_to_bank) {
                        off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%02hx:", obj->set_memory_breakpoint.to_bank);
                    }
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%04hx", obj->set_memory_breakpoint.to_address);
                }
                if (obj->set_memory_breakpoint.inclusive) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, " inclusive");
                }
                GB_debugger_execute_command(gb, break_command);
            }

            if ((obj->set_memory_breakpoint.break_type & GB_BREAK_EXECUTE) == GB_BREAK_EXECUTE)
            {
                char break_command[1024] = { '\0' };
                int off = 0;
                off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "breakpoint ");
                if (obj->set_memory_breakpoint.has_from_bank) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%02hx:", ((unsigned short)(obj->set_memory_breakpoint.from_bank) & 0xff));
                }
                off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%04hx", obj->set_memory_breakpoint.from_address);
                if (obj->set_memory_breakpoint.has_to) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, " to ");
                    if (obj->set_memory_breakpoint.has_to_bank) {
                        off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%02hx:", obj->set_memory_breakpoint.to_bank);
                    }
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, "$%04hx", obj->set_memory_breakpoint.to_address);
                }
                if (obj->set_memory_breakpoint.inclusive) {
                    off += snprintf(break_command + off, (sizeof break_command / sizeof (char)) - off, " inclusive");
                }
                GB_debugger_execute_command(gb, break_command);
            }
        }
    }

    return false;
}

static bool validate_lws_user_get_register_value_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "register",
            true,
            PROP_STRING,
            0,
    };

    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
            &expected_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1 = {
            &expected_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };

    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        NULL,
    };

    return validate_lws_user_event_generic("get_register_value", json, expected, input);
}

static bool parse_lws_user_get_register_value_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (json != NULL && obj_out != NULL) {
        cJSON* reg = cJSON_GetObjectItem(json, "register");
        char* reg_str = cJSON_GetStringValue(reg);

        if (strlen(reg_str) < (sizeof obj_out->get_register_value.reg / sizeof(char))) {
            memset(&obj_out->get_register_value, '\0', sizeof obj_out->get_register_value);

            strcpy(((char *)(obj_out->get_register_value.reg)), reg_str);
            return true;
        }
    }
    return false;
}

static void debug_print_lws_user_get_register_value_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] get_register_value event received: %s\n", obj->get_register_value.reg);
}

static bool execute_lws_user_get_register_value_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            uint16_t reg_value = 0;
            bool found_reg = false;
            if (stricmp((char *)(obj->get_register_value.reg), "a") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_A);
            } 
            else if (stricmp((char *)(obj->get_register_value.reg), "f") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_F);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "b") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_B);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "c") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_C);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "d") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_D);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "e") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_E);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "h") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_H);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "l") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_L);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "af") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_AF);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "bc") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_BC);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "de") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_DE);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "hl") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_HL);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "sp") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_SP);
            }
            else if (stricmp((char *)(obj->get_register_value.reg), "pc") == 0)
            {
                found_reg = true;
                reg_value = GB_read_register(gb, GB_ACCESS_REGISTER_PC);
            }
             
            if (found_reg)
            {
                if (LWS_lock_queue(lws, true))
                {
                    if (!LWS_queue_full(lws))
                    {
                        char event[10240] = { 0 };
                        snprintf(event, sizeof event / sizeof(char) - 1, "{ \"event\": \"get_register_value\", \"register\": \"%s\", \"value\": %hu }", (char*)(obj->get_register_value.reg), reg_value);
                        if (!LWS_queue_message_json(lws, event))
                        {
                            GB_log(gb, "Failed to enqueue to debug break callback.\n");
                        }
                    }
                    LWS_unlock_queue(lws);
                    GB_log(gb, "after LWS_unlock_queue.\n");
                }
                else {
                    GB_log(gb, "Failed to lock queue to debug break callback.\n");
                }
            }
            return found_reg;
        }
    }

    return false;
}

static bool validate_lws_user_set_register_value_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "register",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_2 = {
            NULL,
            "value",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };

    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        &expected_2,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
            &expected_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1 = {
            &expected_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_2 = {
            &expected_2,
            NULL,
            false,
            0,
            0,
            NULL,
    };

    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        &input_2,
        NULL,
    };

    return validate_lws_user_event_generic("set_register_value", json, expected, input);
}

static bool parse_lws_user_set_register_value_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (json != NULL && obj_out != NULL) {
        cJSON* reg = cJSON_GetObjectItem(json, "register");
        cJSON* value = cJSON_GetObjectItem(json, "value");
        char* reg_str = cJSON_GetStringValue(reg);

        if (strlen(reg_str) < (sizeof obj_out->set_register_value.reg / sizeof(char))) {
            memset(&obj_out->set_register_value, '\0', sizeof obj_out->set_register_value);

            strcpy(((char*)(obj_out->set_register_value.reg)), reg_str);
        }

        if (cJSON_IsString(value)) {
            char* value_str = cJSON_GetStringValue(value);
            fprintf(stderr, "value_str: %s\n", value_str);
            if (strncasecmpwrap("0x", value_str, 2) == 0)
            {
                unsigned long long value_number = 0;
                sscanf(value_str, "0x%llx", &value_number);
                obj_out->set_register_value.value = (unsigned short)(value_number & 0xFFFFULL);
            }
            else {
                double value_number = 0;
                sscanf(value_str, "%lf", &value_number);
                obj_out->set_register_value.value = (unsigned short)lround(value_number);
            }
        }
        else {
            double value_number = cJSON_GetNumberValue(value);
            fprintf(stderr, "value_number: %lf\n", value_number);
            obj_out->set_register_value.value = (unsigned short)lround(value_number);
        }
        return true;
    }
    return false;
}

static void debug_print_lws_user_set_register_value_event(LWS_interface_t* lws, EventData_t* obj)
{
    fprintf(stderr, "[SDL] set_register_value event received: %s, value = %hx\n", obj->set_register_value.reg, obj->set_register_value.value);
}

static bool execute_lws_user_set_register_value_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            uint16_t reg_value = obj->set_register_value.value;
            bool found_reg = false;
            if (stricmp((char*)(obj->set_register_value.reg), "a") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_A, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "f") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_F, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "b") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_B, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "c") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_C, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "d") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_D, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "e") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_E, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "h") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_H, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "l") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_L, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "af") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_AF, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "bc") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_BC, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "de") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_DE, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "hl") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_HL, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "sp") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_SP, reg_value);
            }
            else if (stricmp((char*)(obj->set_register_value.reg), "pc") == 0)
            {
                found_reg = true;
                GB_write_register(gb, GB_ACCESS_REGISTER_PC, reg_value);
            }

            if (found_reg)
            {
                fprintf(stderr, "[SDL] set_register_value event reg_value of: %s = 0x%04hx\n", obj->set_register_value.reg, reg_value);
            }
            return found_reg;
        }
    }

    return false;
}

static bool validate_lws_user_set_memory_byte_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "address",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_2 = {
            NULL,
            "bank",
            false,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_3 = {
            NULL,
            "value",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };

    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        &expected_2,
        &expected_3,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
            &expected_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1 = {
            &expected_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_2 = {
            &expected_2,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_3 = {
            &expected_3,
            NULL,
            false,
            0,
            0,
            NULL,
    };

    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        &input_2,
        &input_3,
        NULL,
    };

    return validate_lws_user_event_generic("set_memory_byte", json, expected, input);
}

static bool parse_lws_user_set_memory_byte_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (json != NULL && obj_out != NULL) {
        cJSON* address = cJSON_GetObjectItem(json, "address");
        cJSON* bank = cJSON_GetObjectItem(json, "bank");
        cJSON* value = cJSON_GetObjectItem(json, "value");

        if (cJSON_IsString(address)) {
            char* address_str = cJSON_GetStringValue(address);
            fprintf(stderr, "address_str: %s\n", address_str);
            if (strncasecmpwrap("0x", address_str, 2) == 0)
            {
                unsigned long long address_number = 0;
                sscanf(address_str, "0x%llx", &address_number);
                obj_out->set_memory.address = (unsigned short)(address_number & 0xFFFFULL);
            }
            else {
                double address_number = 0;
                sscanf(address_str, "%lf", &address_number);
                obj_out->set_memory.address = (unsigned short)lround(address_number);
            }
        }
        else {
            double address_number = cJSON_GetNumberValue(address);
            fprintf(stderr, "address_number: %lf\n", address_number);
            obj_out->set_memory.address = (unsigned short)lround(address_number);
        }

        obj_out->set_memory.has_bank = false;
        obj_out->set_memory.bank = 0;
        if (bank)
        {
            obj_out->set_memory.has_bank = true;
            if (cJSON_IsString(bank)) {
                char* bank_str = cJSON_GetStringValue(bank);
                fprintf(stderr, "bank_str: %s\n", bank_str);
                if (strncasecmpwrap("0x", bank_str, 2) == 0)
                {
                    unsigned long long bank_number = 0;
                    sscanf(bank_str, "0x%llx", &bank_number);
                    obj_out->set_memory.bank = (unsigned char)(bank_number & 0xFFULL);
                }
                else {
                    double bank_number = 0;
                    sscanf(bank_str, "%lf", &bank_number);
                    obj_out->set_memory.bank = (unsigned char)lround(bank_number);
                }
            }
            else {
                double bank_number = cJSON_GetNumberValue(bank);
                fprintf(stderr, "bank_number: %lf\n", bank_number);
                obj_out->set_memory.bank = (unsigned char)lround(bank_number);
            }
        }

        if (cJSON_IsString(value)) {
            char* value_str = cJSON_GetStringValue(value);
            fprintf(stderr, "value_str: %s\n", value_str);
            if (strncasecmpwrap("0x", value_str, 2) == 0)
            {
                unsigned long long value_number = 0;
                sscanf(value_str, "0x%llx", &value_number);
                obj_out->set_memory.value = (unsigned short)(value_number & 0xFFFFULL);
            }
            else {
                double value_number = 0;
                sscanf(value_str, "%lf", &value_number);
                obj_out->set_memory.value = (unsigned short)lround(value_number);
            }
        }
        else {
            double value_number = cJSON_GetNumberValue(value);
            fprintf(stderr, "value_number: %lf\n", value_number);
            obj_out->set_memory.value = (unsigned short)lround(value_number);
        }
        return true;
    }
    return false;
}

static void debug_print_lws_user_set_memory_byte_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (obj->set_memory.has_bank)
    {
        fprintf(stderr, "[SDL] set_memory_byte event received: address: 0x%02x:0x%04x, value = %hx\n", obj->set_memory.bank, obj->set_memory.address, obj->set_memory.value);
    }
    else
    {
        fprintf(stderr, "[SDL] set_memory_byte event received: address: 0x%04x, value = %hx\n", obj->set_memory.address, obj->set_memory.value);
    }
}

static bool execute_lws_user_set_memory_byte_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            unsigned char* bank = NULL;
            if (obj->set_memory.has_bank)
            {
                bank = &obj->set_memory.bank;
            }

            GB_write_memory_without_callbacks(gb, obj->set_memory.address, bank, (unsigned char)(obj->set_memory.value & 0xFF));
            return true;
        }
    }

    return false;
}

static bool validate_lws_user_set_memory_word_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "address",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_2 = {
            NULL,
            "bank",
            false,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_3 = {
            NULL,
            "value",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };

    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        &expected_2,
        &expected_3,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
            &expected_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1 = {
            &expected_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_2 = {
            &expected_2,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_3 = {
            &expected_3,
            NULL,
            false,
            0,
            0,
            NULL,
    };

    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        &input_2,
        &input_3,
        NULL,
    };

    return validate_lws_user_event_generic("set_memory_word", json, expected, input);
}

static bool parse_lws_user_set_memory_word_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (json != NULL && obj_out != NULL) {
        cJSON* address = cJSON_GetObjectItem(json, "address");
        cJSON* bank = cJSON_GetObjectItem(json, "bank");
        cJSON* value = cJSON_GetObjectItem(json, "value");

        if (cJSON_IsString(address)) {
            char* address_str = cJSON_GetStringValue(address);
            fprintf(stderr, "address_str: %s\n", address_str);
            if (strncasecmpwrap("0x", address_str, 2) == 0)
            {
                unsigned long long address_number = 0;
                sscanf(address_str, "0x%llx", &address_number);
                obj_out->set_memory.address = (unsigned short)(address_number & 0xFFFFULL);
            }
            else {
                double address_number = 0;
                sscanf(address_str, "%lf", &address_number);
                obj_out->set_memory.address = (unsigned short)lround(address_number);
            }
        }
        else {
            double address_number = cJSON_GetNumberValue(address);
            fprintf(stderr, "address_number: %lf\n", address_number);
            obj_out->set_memory.address = (unsigned short)lround(address_number);
        }

        obj_out->set_memory.has_bank = false;
        obj_out->set_memory.bank = 0;
        if (bank)
        {
            obj_out->set_memory.has_bank = true;
            if (cJSON_IsString(bank)) {
                char* bank_str = cJSON_GetStringValue(bank);
                fprintf(stderr, "bank_str: %s\n", bank_str);
                if (strncasecmpwrap("0x", bank_str, 2) == 0)
                {
                    unsigned long long bank_number = 0;
                    sscanf(bank_str, "0x%llx", &bank_number);
                    obj_out->set_memory.bank = (unsigned char)(bank_number & 0xFFULL);
                }
                else {
                    double bank_number = 0;
                    sscanf(bank_str, "%lf", &bank_number);
                    obj_out->set_memory.bank = (unsigned char)lround(bank_number);
                }
            }
            else {
                double bank_number = cJSON_GetNumberValue(bank);
                fprintf(stderr, "bank_number: %lf\n", bank_number);
                obj_out->set_memory.bank = (unsigned char)lround(bank_number);
            }
        }

        if (cJSON_IsString(value)) {
            char* value_str = cJSON_GetStringValue(value);
            fprintf(stderr, "value_str: %s\n", value_str);
            if (strncasecmpwrap("0x", value_str, 2) == 0)
            {
                unsigned long long value_number = 0;
                sscanf(value_str, "0x%llx", &value_number);
                obj_out->set_memory.value = (unsigned short)(value_number & 0xFFFFULL);
            }
            else {
                double value_number = 0;
                sscanf(value_str, "%lf", &value_number);
                obj_out->set_memory.value = (unsigned short)lround(value_number);
            }
        }
        else {
            double value_number = cJSON_GetNumberValue(value);
            fprintf(stderr, "value_number: %lf\n", value_number);
            obj_out->set_memory.value = (unsigned short)lround(value_number);
        }
        return true;
    }
    return false;
}

static void debug_print_lws_user_set_memory_word_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (obj->set_memory.has_bank)
    {
        fprintf(stderr, "[SDL] set_memory_word event received: address: 0x%02x:0x%04x, value = %hx\n", obj->set_memory.bank, obj->set_memory.address, obj->set_memory.value);
    }
    else
    {
        fprintf(stderr, "[SDL] set_memory_word event received: address: 0x%04x, value = %hx\n", obj->set_memory.address, obj->set_memory.value);
    }
}

static bool execute_lws_user_set_memory_word_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            unsigned char* bank = NULL;
            if (obj->set_memory.has_bank)
            {
                bank = &obj->set_memory.bank;
            }

            GB_write_memory_without_callbacks(gb, obj->set_memory.address, bank, (unsigned char)(obj->set_memory.value & 0xFF));
            GB_write_memory_without_callbacks(gb, obj->set_memory.address + 1, bank, (unsigned char)((obj->set_memory.value >> 8) & 0xFF));
            return true;
        }
    }

    return false;
}

static bool validate_lws_user_get_memory_byte_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "address",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_2 = {
            NULL,
            "bank",
            false,
            PROP_STRING | PROP_NUMBER,
            0,
    };

    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        &expected_2,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
            &expected_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1 = {
            &expected_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_2 = {
            &expected_2,
            NULL,
            false,
            0,
            0,
            NULL,
    };

    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        &input_2,
        NULL,
    };

    return validate_lws_user_event_generic("get_memory_byte", json, expected, input);
}

static bool parse_lws_user_get_memory_byte_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (json != NULL && obj_out != NULL) {
        cJSON* address = cJSON_GetObjectItem(json, "address");
        cJSON* bank = cJSON_GetObjectItem(json, "bank");

        if (cJSON_IsString(address)) {
            char* address_str = cJSON_GetStringValue(address);
            fprintf(stderr, "address_str: %s\n", address_str);
            if (strncasecmpwrap("0x", address_str, 2) == 0)
            {
                unsigned long long address_number = 0;
                sscanf(address_str, "0x%llx", &address_number);
                obj_out->get_memory.address = (unsigned short)(address_number & 0xFFFFULL);
            }
            else {
                double address_number = 0;
                sscanf(address_str, "%lf", &address_number);
                obj_out->get_memory.address = (unsigned short)lround(address_number);
            }
        }
        else {
            double address_number = cJSON_GetNumberValue(address);
            fprintf(stderr, "address_number: %lf\n", address_number);
            obj_out->get_memory.address = (unsigned short)lround(address_number);
        }

        obj_out->get_memory.has_bank = false;
        obj_out->get_memory.bank = 0;
        if (bank)
        {
            obj_out->get_memory.has_bank = true;
            if (cJSON_IsString(bank)) {
                char* bank_str = cJSON_GetStringValue(bank);
                fprintf(stderr, "bank_str: %s\n", bank_str);
                if (strncasecmpwrap("0x", bank_str, 2) == 0)
                {
                    unsigned long long bank_number = 0;
                    sscanf(bank_str, "0x%llx", &bank_number);
                    obj_out->get_memory.bank = (unsigned char)(bank_number & 0xFFULL);
                }
                else {
                    double bank_number = 0;
                    sscanf(bank_str, "%lf", &bank_number);
                    obj_out->get_memory.bank = (unsigned char)lround(bank_number);
                }
            }
            else {
                double bank_number = cJSON_GetNumberValue(bank);
                fprintf(stderr, "bank_number: %lf\n", bank_number);
                obj_out->get_memory.bank = (unsigned char)lround(bank_number);
            }
        }

        return true;
    }
    return false;
}

static void debug_print_lws_user_get_memory_byte_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (obj->get_memory.has_bank)
    {
        fprintf(stderr, "[SDL] get_memory_byte event received: address: 0x%02x:0x%04x\n", obj->get_memory.bank, obj->get_memory.address);
    }
    else
    {
        fprintf(stderr, "[SDL] get_memory_byte event received: address: 0x%04x\n", obj->get_memory.address);
    }
}

static bool execute_lws_user_get_memory_byte_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            unsigned char* bank = NULL;
            uint16_t value = 0;
            if (obj->get_memory.has_bank)
            {
                bank = &obj->get_memory.bank;
            }

            value |= GB_read_memory_without_callbacks(gb, obj->get_memory.address, bank);
            if (LWS_lock_queue(lws, true))
            {
                if (!LWS_queue_full(lws))
                {
                    char event[10240] = { 0 };
                    snprintf(event, sizeof event / sizeof(char) - 1, "{ \"event\": \"get_memory_byte\", \"value\": %hu }", value);
                    if (!LWS_queue_message_json(lws, event))
                    {
                        GB_log(gb, "Failed to enqueue to debug break callback.\n");
                    }
                }
                LWS_unlock_queue(lws);
                GB_log(gb, "after LWS_unlock_queue.\n");
            }
            else {
                GB_log(gb, "Failed to lock queue to debug break callback.\n");
            }
            return true;
        }
    }

    return false;
}

static bool validate_lws_user_get_memory_word_event(LWS_interface_t* lws, cJSON* json)
{
    static const User_Event_Json_Expected_Input_t expected_0 = {
            NULL,
            "event",
            true,
            PROP_STRING,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_1 = {
            NULL,
            "address",
            true,
            PROP_STRING | PROP_NUMBER,
            0,
    };
    static const User_Event_Json_Expected_Input_t expected_2 = {
            NULL,
            "bank",
            false,
            PROP_STRING | PROP_NUMBER,
            0,
    };

    static const User_Event_Json_Expected_Input_t* expected[] = {
        &expected_0,
        &expected_1,
        &expected_2,
        NULL,
    };

    User_Event_Json_Input_t input_0 = {
            &expected_0,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_1 = {
            &expected_1,
            NULL,
            false,
            0,
            0,
            NULL,
    };
    User_Event_Json_Input_t input_2 = {
            &expected_2,
            NULL,
            false,
            0,
            0,
            NULL,
    };

    User_Event_Json_Input_t* input[] = {
        &input_0,
        &input_1,
        &input_2,
        NULL,
    };

    return validate_lws_user_event_generic("get_memory_word", json, expected, input);
}

static bool parse_lws_user_get_memory_word_event(LWS_interface_t* lws, cJSON* json, EventData_t* obj_out)
{
    if (json != NULL && obj_out != NULL) {
        cJSON* address = cJSON_GetObjectItem(json, "address");
        cJSON* bank = cJSON_GetObjectItem(json, "bank");

        if (cJSON_IsString(address)) {
            char* address_str = cJSON_GetStringValue(address);
            fprintf(stderr, "address_str: %s\n", address_str);
            if (strncasecmpwrap("0x", address_str, 2) == 0)
            {
                unsigned long long address_number = 0;
                sscanf(address_str, "0x%llx", &address_number);
                obj_out->get_memory.address = (unsigned short)(address_number & 0xFFFFULL);
            }
            else {
                double address_number = 0;
                sscanf(address_str, "%lf", &address_number);
                obj_out->get_memory.address = (unsigned short)lround(address_number);
            }
        }
        else {
            double address_number = cJSON_GetNumberValue(address);
            fprintf(stderr, "address_number: %lf\n", address_number);
            obj_out->get_memory.address = (unsigned short)lround(address_number);
        }

        obj_out->get_memory.has_bank = false;
        obj_out->get_memory.bank = 0;
        if (bank)
        {
            obj_out->get_memory.has_bank = true;
            if (cJSON_IsString(bank)) {
                char* bank_str = cJSON_GetStringValue(bank);
                fprintf(stderr, "bank_str: %s\n", bank_str);
                if (strncasecmpwrap("0x", bank_str, 2) == 0)
                {
                    unsigned long long bank_number = 0;
                    sscanf(bank_str, "0x%llx", &bank_number);
                    obj_out->get_memory.bank = (unsigned char)(bank_number & 0xFFULL);
                }
                else {
                    double bank_number = 0;
                    sscanf(bank_str, "%lf", &bank_number);
                    obj_out->get_memory.bank = (unsigned char)lround(bank_number);
                }
            }
            else {
                double bank_number = cJSON_GetNumberValue(bank);
                fprintf(stderr, "bank_number: %lf\n", bank_number);
                obj_out->get_memory.bank = (unsigned char)lround(bank_number);
            }
        }

        return true;
    }
    return false;
}

static void debug_print_lws_user_get_memory_word_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (obj->get_memory.has_bank)
    {
        fprintf(stderr, "[SDL] get_memory_word event received: address: 0x%02x:0x%04x\n", obj->get_memory.bank, obj->get_memory.address);
    }
    else
    {
        fprintf(stderr, "[SDL] get_memory_word event received: address: 0x%04x\n", obj->get_memory.address);
    }
}

static bool execute_lws_user_get_memory_word_event(LWS_interface_t* lws, EventData_t* obj)
{
    if (lws) {
        GB_gameboy_t* gb = LWS_get_gb(lws);
        if (gb) {
            unsigned char* bank = NULL;
            uint16_t value = 0;
            if (obj->get_memory.has_bank)
            {
                bank = &obj->get_memory.bank;
            }

            value |= (GB_read_memory_without_callbacks(gb, obj->get_memory.address + 1, bank) << 8);
            value |= GB_read_memory_without_callbacks(gb, obj->get_memory.address, bank);

            if (LWS_lock_queue(lws, true))
            {
                if (!LWS_queue_full(lws))
                {
                    char event[10240] = { 0 };
                    snprintf(event, sizeof event / sizeof(char) - 1, "{ \"event\": \"get_memory_word\", \"value\": %hu }", value);
                    if (!LWS_queue_message_json(lws, event))
                    {
                        GB_log(gb, "Failed to enqueue to debug break callback.\n");
                    }
                }
                LWS_unlock_queue(lws);
                GB_log(gb, "after LWS_unlock_queue.\n");
            }
            else {
                GB_log(gb, "Failed to lock queue to debug break callback.\n");
            }
            return true;
        }
    }

    return false;
}

CJSON_PUBLIC(cJSON_bool) cJSON_HasObjectItemCaseSensitive(const cJSON* object, const char* string)
{
    return cJSON_GetObjectItemCaseSensitive(object, string) ? 1 : 0;
}

static EventLookup_t lws_user_events_lookup[] = {
    {
        "test",
        validate_lws_user_test_event,
        parse_lws_user_test_event,
        debug_print_lws_user_test_event,
        execute_lws_user_test_event,
    },
    {
        "load_rom",
        validate_lws_user_load_rom_event,
        parse_lws_user_load_rom_event,
        debug_print_lws_user_load_rom_event,
        execute_lws_user_load_rom_event,
    },
    {
        "hard_reset",
        validate_lws_user_hard_reset_event,
        parse_lws_user_hard_reset_event,
        debug_print_lws_user_hard_reset_event,
        execute_lws_user_hard_reset_event,
    },
    {
        "hard_pause",
        validate_lws_user_hard_pause_event,
        parse_lws_user_hard_pause_event,
        debug_print_lws_user_hard_pause_event,
        execute_lws_user_hard_pause_event,
    },
    {
        "debug_continue",
        validate_lws_user_debug_continue_event,
        parse_lws_user_debug_continue_event,
        debug_print_lws_user_debug_continue_event,
        execute_lws_user_debug_continue_event,
    },
    {
        "debug_break",
        validate_lws_user_debug_break_event,
        parse_lws_user_debug_break_event,
        debug_print_lws_user_debug_break_event,
        execute_lws_user_debug_break_event,
    },
    {
        "set_memory_breakpoint",
        validate_lws_user_set_memory_breakpoint_event,
        parse_lws_user_set_memory_breakpoint_event,
        debug_print_lws_user_set_memory_breakpoint_event,
        execute_lws_user_set_memory_breakpoint_event,
    },
    {
        "get_register_value",
        validate_lws_user_get_register_value_event,
        parse_lws_user_get_register_value_event,
        debug_print_lws_user_get_register_value_event,
        execute_lws_user_get_register_value_event,
    },
    {
        "set_register_value",
        validate_lws_user_set_register_value_event,
        parse_lws_user_set_register_value_event,
        debug_print_lws_user_set_register_value_event,
        execute_lws_user_set_register_value_event,
    },
    {
        "set_memory_byte",
        validate_lws_user_set_memory_byte_event,
        parse_lws_user_set_memory_byte_event,
        debug_print_lws_user_set_memory_byte_event,
        execute_lws_user_set_memory_byte_event,
    },
    {
        "set_memory_word",
        validate_lws_user_set_memory_word_event,
        parse_lws_user_set_memory_word_event,
        debug_print_lws_user_set_memory_word_event,
        execute_lws_user_set_memory_word_event,
    },
    {
        "get_memory_byte",
        validate_lws_user_get_memory_byte_event,
        parse_lws_user_get_memory_byte_event,
        debug_print_lws_user_get_memory_byte_event,
        execute_lws_user_get_memory_byte_event,
    },
    {
        "get_memory_word",
        validate_lws_user_get_memory_word_event,
        parse_lws_user_get_memory_word_event,
        debug_print_lws_user_get_memory_word_event,
        execute_lws_user_get_memory_word_event,
    },
};

static int comp_EventLookup_t(const void* a, const void* b)
{
    if (a == NULL && b == NULL)
    {
        return 0;
    }
    else if (a != NULL && b == NULL) {
        return -1;
    }
    else if (a == NULL && b != NULL) {
        return 1;
    }
    else {
        EventLookup_t* ae = (EventLookup_t*)a;
        EventLookup_t* be = (EventLookup_t*)b;

        if (ae->event_id == NULL && be->event_id == NULL)
        {
            return 0;
        }
        else if (ae->event_id != NULL && be->event_id == NULL)
        {
            return -1;
        }
        else if (ae->event_id == NULL && be->event_id != NULL)
        {
            return 1;
        }
        else {
            return strcmp(ae->event_id, be->event_id);
        }
    }
}

static bool lock_lws_queue(LWS_interface_t* lws, void* lock, bool block)
{
    if (!block) {
        return (SDL_TryLockMutex((SDL_mutex*) lock) == 0);
    }
    else {
        return (SDL_LockMutex((SDL_mutex *) lock) == 0);
    }
}

static bool unlock_lws_queue(LWS_interface_t* lws, void* lock)
{
    return SDL_UnlockMutex((SDL_mutex*)lock) == 0;
}

static void* allocate_lws_queue_lock(LWS_interface_t* lws)
{
    if (lws) {
        return (void*)SDL_CreateMutex();
    }
    else {
        return NULL;
    }
}

static void free_lws_queue_lock(LWS_interface_t* lws, void* queue_lock_ptr)
{
    if (lws && queue_lock_ptr) 
    {
        SDL_DestroyMutex((SDL_mutex *)queue_lock_ptr);
    }
}

static bool push_event_from_lws(LWS_interface_t* lws, void* msg, size_t len)
{
    size_t char_count = len / sizeof(char);
    char* str;
    SDL_Event event;
    int push_res;

    if ((len % sizeof(char)) != 0)
        char_count++;

    LWS_log(lws, "[LWS] Received: %.*s\n", (int)char_count, (char*)msg);

    str = (char*)SDL_calloc(char_count + 1, sizeof(char));
    memcpy(str, msg, len);

    event.type = SDL_USEREVENT;
    event.user.data1 = str;
    event.user.data2 = lws;
    push_res = (SDL_PushEvent(&event) == 1);
    LWS_log(lws, "[LWS] Event sent to sdl, status: %d\n", push_res);
    return push_res;
}

bool handle_lws_sdl_userevent(SDL_UserEvent *userevent)
{
    if (userevent && userevent->data1 && userevent->data2)
    {
        char* str = userevent->data1;
        cJSON* json = NULL;
        LWS_interface_t* lws = userevent->data2;
        fprintf(stderr, "[SDL] received event: %s\n", str);

        json = cJSON_Parse(str);
        if (json)
        {
            if (cJSON_IsObject(json))
            {
                if (cJSON_HasObjectItemCaseSensitive(json, "event"))
                {
                    cJSON* event_obj = cJSON_GetObjectItemCaseSensitive(json, "event");

                    if (cJSON_IsString(event_obj))
                    {
                        char* event = cJSON_GetStringValue(event_obj);
                        EventLookup_t lookup_key = {
                            event,
                            (bool (*)(LWS_interface_t*, cJSON*))NULL,
                            (bool (*)(LWS_interface_t*, cJSON*, EventData_t*))NULL,
                            (void (*)(LWS_interface_t*, EventData_t*))NULL,
                            (bool (*)(LWS_interface_t*, EventData_t*))NULL,
                        };
                        void* matching_event_ptr = bsearch(&lookup_key, lws_user_events_lookup, sizeof lws_user_events_lookup / sizeof lws_user_events_lookup[0], sizeof lws_user_events_lookup[0], comp_EventLookup_t);
                        if (matching_event_ptr != NULL)
                        {
                            EventLookup_t* matching_event = (EventLookup_t*)matching_event_ptr;
                            if (matching_event->validate_fn(lws, json))
                            {
                                EventData_t event_obj;
                                if (matching_event->parse_fn(lws, json, &event_obj))
                                {
                                    matching_event->debug_print_fn(lws, &event_obj);
                                    if (!matching_event->execute_fn(lws, &event_obj))
                                    {
                                        fprintf(stderr, "[SDL] execute failed for event type: %s\n", event);
                                    }
                                }
                            }
                        }
                        else 
                        {
                            fprintf(stderr, "[SDL] unexpected user data (unexpected \"event\" value): %s\n", event);
                        }
                    }
                    else {
                        char* json_str = cJSON_Print(json);
                        if (json_str)
                        {
                            fprintf(stderr, "[SDL] unexpected user data (expected: \"event\" is string): %s\n", json_str);
                            cJSON_free(json_str);
                            json_str = NULL;
                        }
                    }
                }
                else {
                    char* json_str = cJSON_Print(json);
                    if (json_str)
                    {
                        fprintf(stderr, "[SDL] unexpected user data (missing \"event\" field): %s\n", json_str);
                        cJSON_free(json_str);
                        json_str = NULL;
                    }
                }
            }
            else {
                char* json_str = cJSON_Print(json);
                if (json_str)
                {
                    fprintf(stderr, "[SDL] unexpected user data (expected: object): %s\n", json_str);
                    cJSON_free(json_str);
                    json_str = NULL;
                }
            }
            cJSON_Delete(json);
            json = NULL;
        }

        SDL_free(str);
        userevent->data1 = NULL;
        userevent->data2 = NULL;

        return true;
    }
    return false;
}

#endif

int main(int argc, char **argv)
{
#ifndef GB_DISABLE_WEBSOCKET
    cJSON_Hooks cjson_hooks;
    cjson_hooks.malloc_fn = SDL_malloc;
    cjson_hooks.free_fn = SDL_free;
#endif
#ifdef _WIN32
    SetProcessDPIAware();
#endif
#ifdef __APPLE__
    enable_smooth_scrolling();
#endif

    const char *model_string = get_arg_option("--model", &argc, argv);
    bool fullscreen = get_arg_flag("--fullscreen", &argc, argv) || get_arg_flag("-f", &argc, argv);
    bool nogl = get_arg_flag("--nogl", &argc, argv);
    stop_on_start = get_arg_flag("--stop-debugger", &argc, argv) || get_arg_flag("-s", &argc, argv);
    

    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        fprintf(stderr, "SameBoy v" GB_VERSION "\n");
        fprintf(stderr, "Usage: %s [--fullscreen|-f] [--nogl] [--stop-debugger|-s] [--model <model>] <rom>\n", argv[0]);
        exit(1);
    }
    
    if (argc == 2) {
        filename = argv[1];
    }

    signal(SIGINT, debugger_interrupt);
#ifndef _WIN32
    signal(SIGUSR1, debugger_reset);
#endif

    if (SDL_Init(SDL_INIT_EVERYTHING & ~SDL_INIT_AUDIO) < 0) {
        fprintf(stderr, "Couldn't initialize SDL: %s\n", SDL_GetError());
    }
#ifndef GB_DISABLE_WEBSOCKET
    qsort(lws_user_events_lookup, sizeof lws_user_events_lookup / sizeof lws_user_events_lookup[0], sizeof lws_user_events_lookup[0], comp_EventLookup_t);
    cJSON_InitHooks(&cjson_hooks);
    LWS_init(&lws, lock_lws_queue, unlock_lws_queue, allocate_lws_queue_lock, free_lws_queue_lock);
    LWS_set_gb(&lws, &gb);
    LWS_set_push_event_callback(&lws, push_event_from_lws);
    lws_thread = SDL_CreateThread(lws_thread_func, "LWSEventsHandler", NULL);
#endif
    // This is, essentially, best-effort.
    // This function will not be called if the process is terminated in any way, anyhow.
    atexit(SDL_Quit);

#ifndef GB_DISABLE_WEBSOCKET
    if ((console_supported = CON_start(completer, &lines, &lines_lock, &lines_cond, &line_ready_callback, &add_entry))) {
#else
    if ((console_supported = CON_start(completer))) {
#endif
        CON_set_repeat_empty(true);
        CON_printf("SameBoy v" GB_VERSION "\n");
    }
    else {
        fprintf(stderr, "SameBoy v" GB_VERSION "\n");
    }
    
    strcpy(prefs_path, resource_path("prefs.bin"));
    if (access(prefs_path, R_OK | W_OK) != 0) {
        char *prefs_dir = SDL_GetPrefPath("", "SameBoy");
        snprintf(prefs_path, sizeof(prefs_path) - 1, "%sprefs.bin", prefs_dir);
        SDL_free(prefs_dir);
    }
    
    FILE *prefs_file = fopen(prefs_path, "rb");
    if (prefs_file) {
        fread(&configuration, 1, sizeof(configuration), prefs_file);
        fclose(prefs_file);
        
        /* Sanitize for stability */
        configuration.color_correction_mode %= GB_COLOR_CORRECTION_MODERN_ACCURATE + 1;
        configuration.scaling_mode %= GB_SDL_SCALING_MAX;
        configuration.default_scale %= GB_SDL_DEFAULT_SCALE_MAX + 1;
        configuration.blending_mode %= GB_FRAME_BLENDING_MODE_ACCURATE + 1;
        configuration.highpass_mode %= GB_HIGHPASS_MAX;
        configuration.sgb_revision %= SGB_MAX;
        configuration.dmg_palette %= 5;
        if (configuration.dmg_palette) {
            configuration.gui_palette_enabled = true;
        }
        configuration.border_mode %= GB_BORDER_ALWAYS + 1;
        configuration.rumble_mode %= GB_RUMBLE_ALL_GAMES + 1;
        configuration.color_temperature %= 21;
        configuration.bootrom_path[sizeof(configuration.bootrom_path) - 1] = 0;
        configuration.cgb_revision %= GB_MODEL_CGB_E - GB_MODEL_CGB_0 + 1;
        configuration.audio_driver[15] = 0;
        configuration.dmg_palette_name[24] = 0;
        // Fix broken defaults, keys 12-31 should be unmapped by default
        if (configuration.joypad_configuration[31] == 0) {
            memset(configuration.joypad_configuration + 12 , -1, 32 - 12);
        }
        if ((configuration.agb_revision & ~GB_MODEL_GBP_BIT) != GB_MODEL_AGB_A) {
            configuration.agb_revision = GB_MODEL_AGB_A;
        }
        
        if (configuration.rumble_strength > 8 || configuration.rumble_strength == 0) {
            configuration.rumble_strength = 8;
        }
    }
    
    if (configuration.model >= MODEL_MAX) {
        configuration.model = MODEL_CGB;
    }

    if (configuration.default_scale == 0) {
        configuration.default_scale = 2;
    }
    
    if (model_string) {
        handle_model_option(model_string);
    }
    
    atexit(save_configuration);
    atexit(stop_recording);
    
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS,
                configuration.allow_background_controllers? "1" : "0");

    window = SDL_CreateWindow("SameBoy v" GB_VERSION, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                              (configuration.border_mode == GB_BORDER_ALWAYS? 256 : 160) * configuration.default_scale,
                              (configuration.border_mode == GB_BORDER_ALWAYS? 224 : 144) * configuration.default_scale,
                              SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (window == NULL) {
        fputs(SDL_GetError(), stderr);
        exit(1);
    }
    SDL_SetWindowMinimumSize(window, 160, 144);
    
    if (fullscreen) {
        SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
    }

#ifdef _WIN32
    configure_window_corners();
#endif
    
    gl_context = nogl? NULL : SDL_GL_CreateContext(window);
    
    GLint major = 0, minor = 0;
    if (gl_context) {
        glGetIntegerv(GL_MAJOR_VERSION, &major);
        glGetIntegerv(GL_MINOR_VERSION, &minor);
        update_swap_interval();
    }
    
    if (gl_context && major * 0x100 + minor < 0x302) {
        SDL_GL_DeleteContext(gl_context);
        gl_context = NULL;
    }
    
    if (gl_context == NULL) {
        renderer = SDL_CreateRenderer(window, -1, 0);
        texture = SDL_CreateTexture(renderer, SDL_GetWindowPixelFormat(window), SDL_TEXTUREACCESS_STREAMING, 160, 144);
        pixel_format = SDL_AllocFormat(SDL_GetWindowPixelFormat(window));
    }
    else {
        pixel_format = SDL_AllocFormat(SDL_PIXELFORMAT_ABGR8888);
    }
    
    GB_audio_init();

    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);

    if (!init_shader_with_name(&shader, configuration.filter)) {
        init_shader_with_name(&shader, "Pixelated");
    }
    update_viewport();
    
#ifdef _WIN32
    if (!configuration.windows_associations_prompted) {
        configuration.windows_associations_prompted = true;
        save_configuration();
        SDL_MessageBoxButtonData buttons[2] = {
            {
                .flags = SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT,
                .buttonid = 0,
                .text = "No",
            },
            {
                .flags = SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT,
                .buttonid = 1,
                .text = "Yes",
            },
        };
        SDL_MessageBoxData box = {
            .title = "Associate SameBoy with Game Boy ROMs",
            .message = "Would you like to associate SameBoy with Game Boy ROMs?\nThis can be also done later in the Options menu.",
            .numbuttons = 2,
            .buttons = buttons,
        };
        int button;
        SDL_ShowMessageBox(&box, &button);
        if (button) {
            GB_do_windows_association();
        }
    }
#endif
    
    SDL_GL_SetSwapInterval(configuration.vsync_mode);
    
    if (filename == NULL) {
        stop_on_start = false;
        run_gui(false);
    }
    else {
        connect_joypad();
    }
    GB_audio_set_paused(false);
    run(); // Never returns
    return 0;
}
