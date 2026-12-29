// Race Callouts 1.1.0
//
// What it does:
//   * When a race starts, it samples telemetry about once a second.
//   * "Halfway" when the race reaches half distance.
//   * "Final lap" when you start the last lap.
//   * "Weather update" when the weather value changes and stays changed for a few samples.
//   * "Safety Car", "Virtual Safety Car", "Formation lap" and "Green flag" when the session's
//     safety car status changes.
//   * "Yellow flag" and "Red flag" when the session flag changes.
//   * "Fastest lap" (or "Personal best") when your best lap time gets faster.
//   * "Close fight" at the start of a lap when the car ahead is within 1.5 s.
//   * "Ahead of teammate" / "Behind teammate" when the order against your teammate swaps.
//   Each message is shown in the race HUD's central notification (the one the game uses for
//   "DRS enabled" or a fastest lap).
//
// Quiet mode shows only the important calls (safety car, flags, final lap) and puts the rest
// in the last three laps of the race.
//
// Things to know:
//   * Whether the lap counter starts at 1 or at 0. Use the "Lap counter starts at" setting to
//     flip it if a message appears a lap early or late. Every lap change is logged.
//   * The gap, fastest lap and teammate calls need the game's UDP telemetry output on, the same
//     as the rest of this addon. The gap call also needs a newer core (telemetry version 2).
//   * The weather numbers and the safety car status numbers are logged raw. The addon uses the
//     usual F1 values for the safety car status (1 full, 2 virtual, 3 formation).
//
// Only APIs shown in the Swofty headers are used: events, telemetry, HUD toast, settings, log.
// It changes nothing in the game.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <swofty/mixin.hpp>
#include <swofty/events.hpp>
#include <swofty/telemetry.hpp>
#include <swofty/hud.hpp>

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace tel = swofty::telemetry;

// Settings declared in swofty.json under "options". They show up in ADDON SETTINGS.
SWOFTY_SETTING(bool, callout_halfway, true);
SWOFTY_SETTING(bool, callout_final_lap, true);
SWOFTY_SETTING(bool, callout_weather, true);
SWOFTY_SETTING(bool, callout_safety_car, true);
SWOFTY_SETTING(bool, callout_fastest_lap, true);
SWOFTY_SETTING(bool, callout_gap, true);
SWOFTY_SETTING(bool, quiet_mode, false);
SWOFTY_SETTING(int, toast_seconds, 4);
SWOFTY_SETTING(std::string_view, lap_base, "one");  // "one" or "zero"

namespace {

constexpr double kSampleSeconds = 1.0;       // how often telemetry is read
constexpr uint32_t kWeatherStableSamples = 3;  // a changed value must hold this many samples
constexpr double kWeatherCooldown = 60.0;    // seconds between weather messages
constexpr double kWeatherGrace = 30.0;       // ignore weather changes this long after the start
constexpr uint32_t kCloseGapMs = 1500;        // "Close fight" when the car ahead is this close

struct Race {
    bool active = false;
    bool halfway_on = true, final_on = true, weather_on = true;
    bool safety_on = true, fastest_on = true, gap_on = true, quiet = false;
    float seconds = 4.0f;
    int lap_offset = 0;           // 1 when the counter starts at 0
    double accum = 0;             // seconds since the last sample
    double elapsed = 0;           // seconds since race.start
    double since_weather = 1e9;   // seconds since the last weather message

    bool half_done = false, final_done = false;
    bool logged_first = false;
    uint32_t last_raw_lap = 0xFFFFFFFFu;

    int lap = 0, total = 0, pos = 0;  // last sampled values, used by the quiet mode check

    bool weather_seen = false;
    uint32_t weather = 0, weather_candidate = 0, weather_stable = 0;

    bool sc_seen = false;
    uint32_t sc_status = 0;
    bool flag_seen = false;
    uint32_t flag = 0;

    bool best_seen = false;
    float best_time = 0;
    int tmate_index = -1;
    int tmate_rel = 0;  // 1 = player ahead of teammate, -1 = behind, 0 = unknown
};

Race g;

// Show one HUD message. If the icon is unknown on this build, retry without it.
void say(const char *text, const std::string &detail, const char *icon)
{
    auto r = swofty::hud::toast(text, detail, g.seconds, icon);
    if (r == swofty::hud::Result::invalid)
        r = swofty::hud::toast(text, detail, g.seconds);
    if (r != swofty::hud::Result::ok)
        swofty::log("[race-callouts] message '%s' not shown: %s", text, swofty::hud::name(r));
    else
        swofty::log("[race-callouts] shown: %s (%s)", text, detail.c_str());
}

// Quiet mode: let ordinary messages through only in the last three laps of the race.
bool quiet_allows()
{
    if (!g.quiet)
        return true;
    if (g.total < 3)
        return true;
    return g.lap >= g.total - 2;
}

std::string lap_text(int lap, int total, int pos)
{
    std::string s = "Lap " + std::to_string(lap) + " of " + std::to_string(total);
    if (pos > 0)
        s += " - P" + std::to_string(pos);
    return s;
}

std::string time_text(float t)
{
    if (t <= 0.0f)
        return "-";
    int ms = static_cast<int>(t * 1000.0f + 0.5f);
    int m = ms / 60000;
    ms %= 60000;
    int s = ms / 1000;
    ms %= 1000;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%d:%02d.%03d", m, s, ms);
    return buf;
}

void sample()
{
    if (!tel::available())
        return;  // not in a live session (menus, loading)

    tel::SessionState ss{};
    if (tel::session(&ss) != tel::Result::ok)
        return;
    if (ss.participant_count == 0 || ss.participant_count > 24 || ss.player_index >= ss.participant_count)
        return;

    tel::Participant me{};
    if (tel::participant(ss.player_index, &me) != tel::Result::ok)
        return;

    tel::CarState cs{};
    const bool have_car = tel::car(ss.player_index, &cs) == tel::Result::ok;

    const uint32_t raw = me.lap;
    const int lap = static_cast<int>(raw) + g.lap_offset;
    const int total = static_cast<int>(ss.total_laps);
    const int pos = me.position;
    g.lap = lap;
    g.total = total;
    g.pos = pos;

    if (!g.logged_first) {
        g.logged_first = true;
        swofty::log("[race-callouts] first sample: raw lap %u, total laps %u, position %d, weather %u, "
                    "flag %u, safety car %u, session time %.1f s, lap offset %d",
                    raw, ss.total_laps, pos, ss.weather, ss.flag, ss.safety_car_status,
                    static_cast<double>(ss.session_time), g.lap_offset);
    }
    if (raw != g.last_raw_lap) {
        const bool first_sample = g.last_raw_lap == 0xFFFFFFFFu;
        g.last_raw_lap = raw;
        swofty::log("[race-callouts] lap change: raw %u -> lap %d of %d, P%d, weather %u, "
                    "safety car %u",
                    raw, lap, total, pos, ss.weather, ss.safety_car_status);

        // At each new lap (not the first sample): teammate order swap.
        if (!first_sample && g.gap_on && total >= 3 && g.tmate_index >= 0 && pos > 0) {
            tel::Participant tm{};
            if (tel::participant(static_cast<uint32_t>(g.tmate_index), &tm) == tel::Result::ok &&
                tm.position > 0) {
                const int rel = pos < tm.position ? 1 : (pos > tm.position ? -1 : 0);
                if (rel != 0) {
                    if (g.tmate_rel != 0 && rel != g.tmate_rel && quiet_allows()) {
                        const std::string detail =
                            "You P" + std::to_string(pos) + ", teammate P" + std::to_string(tm.position);
                        say(rel > 0 ? "Ahead of teammate" : "Behind teammate", detail, "");
                    }
                    g.tmate_rel = rel;
                }
            }
        }

        // At each new lap (not the first sample): close fight call.
        if (!first_sample && g.gap_on && total >= 3 && have_car && cs.version >= 2 &&
            (cs.flags & SWOFTY_CAR_FLAG_LAP_DATA) && cs.position > 1 && cs.gap_front_ms > 0 &&
            cs.gap_front_ms <= kCloseGapMs && quiet_allows()) {
            char detail[64];
            std::snprintf(detail, sizeof detail, "%.1f s to P%d", cs.gap_front_ms / 1000.0,
                          cs.position - 1);
            say("Close fight", detail, "");
        }
    }

    // Remember the teammate's participant index once.
    if (g.tmate_index < 0 && me.team != 0) {
        for (uint32_t i = 0; i < ss.participant_count; ++i) {
            if (i == ss.player_index)
                continue;
            tel::Participant p{};
            if (tel::participant(i, &p) == tel::Result::ok && p.team == me.team) {
                g.tmate_index = static_cast<int>(i);
                swofty::log("[race-callouts] teammate is participant %u (%s)", i, p.name);
                break;
            }
        }
    }

    // Safety car status: 0 none, 1 full safety car, 2 virtual safety car, 3 formation lap.
    if (!g.sc_seen) {
        g.sc_seen = true;
        g.sc_status = ss.safety_car_status;
    } else if (ss.safety_car_status != g.sc_status) {
        const uint32_t prev = g.sc_status;
        g.sc_status = ss.safety_car_status;
        swofty::log("[race-callouts] safety car status %u -> %u (flag %u)", prev, g.sc_status,
                    ss.flag);
        if (g.safety_on) {
            if (g.sc_status == 1)
                say("Safety Car", "Safety car deployed", "safety_car");
            else if (g.sc_status == 2)
                say("Virtual Safety Car", "VSC deployed", "virtual_safety_car");
            else if (g.sc_status == 3)
                say("Formation lap", "Formation lap started", "formation_lap");
            else if (g.sc_status == 0 && prev != 0)
                say("Green flag", "Track is clear", "virtual_safety_car_green");
        }
    }

    // Session flag: 1 green, 2 blue, 3 yellow, 4 red.
    if (!g.flag_seen) {
        g.flag_seen = true;
        g.flag = ss.flag;
    } else if (ss.flag != g.flag) {
        const uint32_t prev = g.flag;
        g.flag = ss.flag;
        swofty::log("[race-callouts] flag %u -> %u", prev, g.flag);
        if (g.safety_on) {
            if (g.flag == SWOFTY_FLAG_YELLOW)
                say("Yellow flag", "Caution on track", "generic");
            else if (g.flag == SWOFTY_FLAG_RED)
                say("Red flag", "Session stopped", "red");
        }
    }

    // Weather: remember the first value, then report a change once it has held for a few samples.
    if (!g.weather_seen) {
        g.weather_seen = true;
        g.weather = ss.weather;
        g.weather_candidate = ss.weather;
        g.weather_stable = 0;
    } else if (ss.weather == g.weather) {
        g.weather_stable = 0;
        g.weather_candidate = ss.weather;
    } else {
        if (ss.weather == g.weather_candidate)
            g.weather_stable += 1;
        else {
            g.weather_candidate = ss.weather;
            g.weather_stable = 1;
        }
        if (g.weather_stable >= kWeatherStableSamples) {
            swofty::log("[race-callouts] weather value %u -> %u", g.weather, ss.weather);
            g.weather = ss.weather;
            g.weather_stable = 0;
            if (g.weather_on && g.elapsed >= kWeatherGrace && g.since_weather >= kWeatherCooldown &&
                quiet_allows()) {
                say("Weather update", "Track conditions have changed", "");
                g.since_weather = 0;
            }
        }
    }

    // Fastest lap / personal best: when your own best lap time gets faster.
    if (g.fastest_on && have_car && cs.best_lap_time > 1.0f) {
        if (!g.best_seen) {
            g.best_seen = true;
            g.best_time = cs.best_lap_time;
        } else if (cs.best_lap_time < g.best_time - 0.0005f) {
            g.best_time = cs.best_lap_time;
            // Is anyone else faster? (participants that already set a time)
            bool session_best = true;
            for (uint32_t i = 0; i < ss.participant_count; ++i) {
                if (i == ss.player_index)
                    continue;
                tel::Participant p{};
                if (tel::participant(i, &p) == tel::Result::ok && p.best_lap_time > 0.0f &&
                    p.best_lap_time < cs.best_lap_time - 0.0005f) {
                    session_best = false;
                    break;
                }
            }
            if (quiet_allows()) {
                const std::string detail = time_text(cs.best_lap_time) +
                                           (session_best ? " - fastest of the session"
                                                         : " - new personal best");
                say(session_best ? "Fastest lap" : "Personal best", detail,
                    session_best ? "fast_lap" : "");
            }
        }
    }

    if (total < 3)
        return;  // unknown or very short race length

    if (g.halfway_on && !g.half_done && total >= 4 && lap > total / 2 && quiet_allows()) {
        g.half_done = true;
        say("Halfway", lap_text(lap, total, pos), "checkpoint");
    }
    if (g.final_on && !g.final_done && lap >= total) {
        g.final_done = true;
        say("Final lap", lap_text(lap, total, pos), "chequered");
    }
}

void on_tick(double dt, void *)
{
    if (!g.active)
        return;
    g.elapsed += dt;
    g.since_weather += dt;
    g.accum += dt;
    if (g.accum < kSampleSeconds)
        return;
    g.accum = 0;
    sample();
}

void on_race_start(const SwoftyEvent *, void *)
{
    g = Race{};
    g.active = true;
    g.halfway_on = callout_halfway.get();
    g.final_on = callout_final_lap.get();
    g.weather_on = callout_weather.get();
    g.safety_on = callout_safety_car.get();
    g.fastest_on = callout_fastest_lap.get();
    g.gap_on = callout_gap.get();
    g.quiet = quiet_mode.get();
    g.seconds = static_cast<float>(toast_seconds.get());
    g.lap_offset = lap_base.get() == "zero" ? 1 : 0;
    swofty::log("[race-callouts] race.start seen (halfway %s, final lap %s, weather %s, safety car %s, "
                "fastest lap %s, gap %s, quiet %s, %.0f s, lap base %s, HUD messages %s)",
                g.halfway_on ? "on" : "off", g.final_on ? "on" : "off", g.weather_on ? "on" : "off",
                g.safety_on ? "on" : "off", g.fastest_on ? "on" : "off", g.gap_on ? "on" : "off",
                g.quiet ? "on" : "off", static_cast<double>(g.seconds),
                g.lap_offset ? "zero" : "one",
                swofty::hud::available() ? "available" : "NOT available");
}

void on_career_unloaded(const SwoftyEvent *, void *)
{
    g.active = false;
}

}  // namespace

SWOFTY_ON_LOAD
{
    if (!swofty::events::available()) {
        swofty::log("[race-callouts] events not available on this build; doing nothing");
        return;
    }
    swofty::events::subscribe(SWOFTY_EVENT_RACE_START, on_race_start);
    swofty::events::subscribe(SWOFTY_EVENT_CAREER_UNLOADED, on_career_unloaded);

    const auto fr = swofty::events::on_frame(on_tick);
    if (fr != swofty::events::Result::ok)
        swofty::log("[race-callouts] on_frame unavailable (%s): no callouts will be shown",
                    swofty::events::name(fr));

    swofty::log("[race-callouts] loaded (1.1.0)");
}

SWOFTY_ADDON()
