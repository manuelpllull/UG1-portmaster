#include <platform/config.h>
#include <platform/log.h>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace pf
{

namespace
{

const int MaxEntries = 64;
const int MaxKey     = 32;
const int MaxValue   = 64;
const int MaxLine    = 256;

// Every setting the game reads; other keys are reported as unknown.
const char* const Known[] =
{
    // Player settings.
    "widescreen", "render_resolution", "hud_widescreen", "menu_widescreen", "movies", "button_prompts", "fit_4_3",
    "frame_rate", "car_reflection_interval", "rear_touch", "skip_intro", "render_scale", "show_fps",
    "dpad_and_stick",
    // Cores, logs and the benchmark.
    "use_core3", "core3_tasks", "timing_log", "timing_phases", "hitch_log", "console_log",
    "benchmark", "benchmark_exit", "benchmark_seconds", "benchmark_laps", "benchmark_opponents", "benchmark_track",
    "benchmark_timing_log", "benchmark_mode", "benchmark_car", "benchmark_driver", "benchmark_tuned",
    "benchmark_crashes", "benchmark_light_trails", "benchmark_motion_blur",
    "benchmark_player_physics", "bench_dump_frames",
    // Renderer.
    "alpha_draw_order", "skip_unused_alpha_test", "matrices_on_render_thread", "texture_cache_mb", "texture_async",
    "gxm_precomputed", "gxm_lists", "gxm_core2", "gxm_program_list", "cull_swap", "gles_vbo", "gles_ubo", "gles_pipeline", "gles_pipe_skip_copy", "gles_pipe_preresolve", "gles_pipe_balance", "gles_pipe_defer_wait", "gles_fast_draw", "world_batch_test", "gles_split", "gles_static", "gles_early", "gles_early_min_free_mb", "gles_spread_deletes", "gles_present_queue", "gles_present_images", "gles_presenter_unpinned", "gles_present_pace", "gles_pace_us", "gles_pace_adaptive", "gles_swap_interval", "gles_batch_2d", "gles_sort_opaque", "gles_fast_bind", "gles_merge_static", "audio_helper_core", "unpin_light_threads", "linux_thread_nice", "gles_flush_fbo", "gles_direct_pace", "d3d9_skip_null_handle", "graphics_preset", "draw_distance", "world_batch", "world_batch_mb", "gles_draw_analysis", "debug_frame_dump", "gpu_scene_log", "gpu_probe",
    "particle_precision", "msaa", "shader_precision",
    // Native versions of guest code and their shadow compares.
    "bank_native", "shadow_bank", "coll_native", "shadow_coll", "cull_native", "cull_parallel", "shadow_cull",
    "draw_native", "shadow_draw", "flush_native", "flush_async", "flush_async_core", "flush_async_priority",
    "flush_async_frame", "flares_native", "flares_parallel", "shadow_flares", "cars_native", "shadow_cars",
    "groups_native", "shadow_groups", "views_native", "shadow_views", "view_parts_native", "shadow_view_parts",
    "scene_snapshot", "shadow_scene_snapshot", "shadow_scene_snapshot_join", "shadow_scene_snapshot_topology",
    "scene_thread", "scene_thread_core", "scene_thread_priority", "shadow_scene_thread",
    "load_native", "shadow_load", "math_native", "shadow_math", "ai_native", "shadow_ai", "gjk_native", "shadow_gjk", "contact_native", "shadow_contact", "particles_native", "particles_update",
    "particles_parallel", "particles_direct", "shadow_particles", "prep_native", "shadow_prep",
    "lights_native", "shadow_lights", "world_models_native", "shadow_world_models",
    "scene_callbacks_native", "shadow_scene_callbacks",
    "shift_points_native", "shadow_shift_points", "top_speed_native", "shadow_top_speed",
    "forces_native", "shadow_forces", "rigid_body_native", "shadow_rigid_body", "suspension_native", "shadow_suspension",
    "anim_native", "shadow_anim", "movie_native", "shadow_movie",
};

bool isKnown(const char* key)
{
    for (const char* known : Known)
    {
        if (strcmp(known, key) == 0)
            return true;
    }
    return false;
}

struct Entry
{
    char key[MaxKey];
    char value[MaxValue];
};

Entry s_entries[MaxEntries];
int   s_count = 0;

const char* find(const char* key)
{
    for (int i = 0; i < s_count; ++i)
    {
        if (strcmp(s_entries[i].key, key) == 0)
            return s_entries[i].value;
    }
    return nullptr;
}

bool isSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Trims spaces and line ends in place; returns the trimmed start.
char* trim(char* text)
{
    while (isSpace(*text))
        text++;
    char* end = text + strlen(text);
    while (end > text && isSpace(end[-1]))
        *--end = 0;
    return text;
}

// Reads one line into line; false at the end of the file. A line longer than the buffer is consumed whole and
// returned as too long.
bool readLine(FILE* file, char* line, int size, bool* tooLong)
{
    if (!fgets(line, size, file))
        return false;
    *tooLong = false;
    if (!strchr(line, '\n') && !feof(file))
    {
        *tooLong = true;
        int c;
        while ((c = fgetc(file)) != EOF && c != '\n')
        {
        }
    }
    return true;
}

}

void Config::load(const char* path)
{
    s_count = 0;
    FILE* file = fopen(path, "rt");
    if (!file)
        return;
    char buffer[MaxLine];
    bool tooLong = false;
    for (int number = 1; readLine(file, buffer, sizeof(buffer), &tooLong); ++number)
    {
        char* line = buffer;
        if (number == 1 && strncmp(line,"\xef\xbb\xbf", 3) == 0)
            line += 3;
        if (tooLong)
        {
            logError("config line %d: longer than %d characters, ignored", number, MaxLine - 2);
            continue;
        }
        line = trim(line);
        if (!line[0] || line[0] == '#')
            continue;
        char* separator = strchr(line, '=');
        if (!separator)
        {
            logError("config line %d: no '=', ignored", number);
            continue;
        }
        *separator = 0;
        const char* key = trim(line);
        const char* value = trim(separator + 1);
        if (!key[0] || strlen(key) >= MaxKey || strlen(value) >= MaxValue)
        {
            logError("config line %d: empty key, key over %d or value over %d characters, ignored", number,
                     MaxKey - 1, MaxValue - 1);
            continue;
        }
        const bool known = isKnown(key);
        if (find(key))
        {
            if (known)
                logError("config line %d: %s repeated, first value kept", number, key);
            continue;
        }
        if (s_count == MaxEntries)
        {
            logError("config line %d: more than %d entries, %s ignored", number, MaxEntries, key);
            continue;
        }
        // Unknown keys are kept too, so that a repeat is not reported again; nothing reads them.
        Entry& entry = s_entries[s_count++];
        strcpy(entry.key, key);
        strcpy(entry.value, value);
        if (known)
            logInfo("config %s=%s", entry.key, entry.value);
        else
            logError("config: unknown setting '%s'", entry.key);
    }
    fclose(file);
}

bool Config::tryGetBool(const char* key, bool* value)
{
    const char* text = find(key);
    if (!text)
        return false;
    static const char* const On[] = { "on", "true", "yes", "1" };
    static const char* const Off[] = { "off", "false", "no", "0" };
    for (int i = 0; i < 4; ++i)
    {
        if (strcasecmp(text, On[i]) == 0 || strcasecmp(text, Off[i]) == 0)
        {
            *value = strcasecmp(text, On[i]) == 0;
            return true;
        }
    }
    logError("config %s=%s is not a boolean (on/off, true/false, yes/no, 1/0), ignored", key, text);
    return false;
}

bool Config::tryGetInt(const char* key, int* value)
{
    const char* text = find(key);
    if (!text)
        return false;
    char* end = nullptr;
    errno = 0;
    const long number = strtol(text, &end, 10);
    if (end == text || *end || errno == ERANGE || number < INT_MIN || number > INT_MAX)
    {
        logError("config %s=%s is not an integer, ignored", key, text);
        return false;
    }
    *value = int(number);
    return true;
}

bool Config::getBool(const char* key, bool defaultValue)
{
    bool value = defaultValue;
    return tryGetBool(key, &value) ? value : defaultValue;
}

int Config::getInt(const char* key, int defaultValue)
{
    int value = defaultValue;
    return tryGetInt(key, &value) ? value : defaultValue;
}

const char* Config::getString(const char* key, const char* defaultValue)
{
    const char* value = find(key);
    return value ? value : defaultValue;
}

int Config::getChoice(const char* key, const char* const* names, int count, int defaultIndex)
{
    const char* text = find(key);
    if (!text)
        return defaultIndex;
    for (int i = 0; i < count; ++i)
    {
        if (strcasecmp(text, names[i]) == 0)
            return i;
    }
    char list[MaxLine] = "";
    for (int i = 0; i < count; ++i)
    {
        if (i)
            strncat(list, "/", sizeof(list) - strlen(list) - 1);
        strncat(list, names[i], sizeof(list) - strlen(list) - 1);
    }
    logError("config %s=%s is not one of %s, %s used", key, text, list, names[defaultIndex]);
    return defaultIndex;
}

}
