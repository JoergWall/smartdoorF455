#include "config.hpp"
#include "presence_trigger.hpp"
#include "solar.hpp"
#include "weather.hpp"
#include "weather_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

int g_failures = 0;

void check(bool condition, const std::string& name, const std::string& detail = "")
{
    if (!condition) {
        ++g_failures;
        std::cerr << "[FAIL] " << name;
        if (!detail.empty()) {
            std::cerr << " (" << detail << ")";
        }
        std::cerr << std::endl;
    } else {
        std::cout << "[PASS] " << name << std::endl;
    }
}

std::time_t makeUtcTime(int year, int month, int day, int hour, int minute, int second)
{
    std::tm tmUtc{};
    tmUtc.tm_year = year - 1900;
    tmUtc.tm_mon = month - 1;
    tmUtc.tm_mday = day;
    tmUtc.tm_hour = hour;
    tmUtc.tm_min = minute;
    tmUtc.tm_sec = second;
    return timegm(&tmUtc);
}

class CerrCapture
{
public:
    CerrCapture() : oldBuf_(std::cerr.rdbuf(stream_.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(oldBuf_); }
    std::string str() const { return stream_.str(); }
private:
    std::ostringstream stream_;
    std::streambuf* oldBuf_;
};

void testSolar()
{
    // Frankfurt am Main, Germany
    constexpr double kLat = 50.1109;
    constexpr double kLon = 8.6821;

    // Summer solstice noon UTC (~14:00 CEST) -> clearly daytime, high sun (~62 deg)
    const std::time_t summerNoon = makeUtcTime(2026, 6, 21, 12, 0, 0);
    const double summerElev = solarElevationDeg(kLat, kLon, summerNoon);
    check(isDaytimeAt(kLat, kLon, summerNoon), "solar: Frankfurt summer noon is daytime");
    check(summerElev > 55.0 && summerElev < 66.0, "solar: Frankfurt summer noon elevation in [55, 66] deg",
          "got " + std::to_string(summerElev));

    // Winter solstice midnight UTC (~01:00 CET) -> clearly nighttime, deep below horizon
    const std::time_t winterMidnight = makeUtcTime(2026, 12, 21, 0, 0, 0);
    const double winterElev = solarElevationDeg(kLat, kLon, winterMidnight);
    check(!isDaytimeAt(kLat, kLon, winterMidnight), "solar: Frankfurt winter midnight is nighttime");
    check(winterElev < -55.0 && winterElev > -66.0, "solar: Frankfurt winter midnight elevation in [-66, -55] deg",
          "got " + std::to_string(winterElev));

    // Vernal equinox (2026-03-20): solar noon ~11:30 UTC -> elevation approx (90 - lat) = 39.89 deg
    const std::time_t equinoxNoon = makeUtcTime(2026, 3, 20, 11, 30, 0);
    const double eqNoonElev = solarElevationDeg(kLat, kLon, equinoxNoon);
    check(isDaytimeAt(kLat, kLon, equinoxNoon), "solar: Frankfurt equinox noon is daytime");
    check(std::fabs(eqNoonElev - (90.0 - kLat)) < 2.5, "solar: Frankfurt equinox noon elevation near 90-lat",
          "got " + std::to_string(eqNoonElev));

    // Vernal equinox midnight -> nighttime
    const std::time_t equinoxMidnight = makeUtcTime(2026, 3, 20, 0, 0, 0);
    check(!isDaytimeAt(kLat, kLon, equinoxMidnight), "solar: Frankfurt equinox midnight is nighttime");

    // Equinox sunrise sanity: 04:00 UTC is before sunrise, 07:00 UTC is after sunrise
    check(!isDaytimeAt(kLat, kLon, makeUtcTime(2026, 3, 20, 4, 0, 0)), "solar: Frankfurt equinox 04:00 UTC is night");
    check(isDaytimeAt(kLat, kLon, makeUtcTime(2026, 3, 20, 7, 0, 0)), "solar: Frankfurt equinox 07:00 UTC is day");
}

void testConfig()
{
    const std::string tmpPath = "/tmp/smartdoorF455_unit_test_config.toml";
    {
        std::ofstream out(tmpPath);
        out << R"TOML(
[raspi]
wait_time_until_reauthentication = 5
flag_true = true
flag_str = "yes"
bad_int = "not-a-number"
brightness = 42.5

[colors]
valid = [10, 128, 250]
clamped = [-15, 64, 300]
short_arr = [7, 8]
bad_type = "red"

[camera]
security_level = "invalid_level"
max_spoofs = 2
)TOML";
    }

    Config cfg;
    std::string loadErr;
    check(cfg.loadFile(tmpPath, loadErr), "config: load valid TOML file", loadErr);
    std::remove(tmpPath.c_str());

    // Missing keys -> defaults
    check(cfg.getInt("missing.int_key", 99) == 99, "config: missing int returns default");
    check(cfg.getBool("missing.bool_key", true) == true, "config: missing bool returns default");
    check(cfg.getString("missing.str_key", "fallback") == "fallback", "config: missing string returns default");
    check(std::fabs(cfg.getDouble("missing.dbl_key", 3.14) - 3.14) < 1e-9, "config: missing double returns default");
    const std::array<uint8_t, 3> defColor{1, 2, 3};
    check(cfg.getColor("missing.color", defColor) == defColor, "config: missing color returns default");

    // Valid values
    check(cfg.getInt("raspi.wait_time_until_reauthentication", 3) == 5, "config: valid int parsed");
    check(cfg.getBool("raspi.flag_true", false) == true, "config: valid bool parsed");
    check(cfg.getBool("raspi.flag_str", false) == true, "config: string yes parsed as true");
    check(std::fabs(cfg.getDouble("raspi.brightness", 0.0) - 42.5) < 1e-9, "config: valid double parsed");

    // Valid RGB color without warnings
    {
        CerrCapture cap;
        const auto c = cfg.getColor("colors.valid", defColor);
        const std::array<uint8_t, 3> expected{10, 128, 250};
        check(c == expected, "config: valid RGB color parsed");
        check(cap.str().empty(), "config: valid RGB color emits no warning");
    }

    // Out-of-range RGB color clamping + warning
    {
        CerrCapture cap;
        const auto c = cfg.getColor("colors.clamped", defColor);
        const std::array<uint8_t, 3> expected{0, 64, 255};
        check(c == expected, "config: out-of-range RGB color clamped to [0, 255]");
        check(cap.str().find("out of range") != std::string::npos, "config: clamped RGB color emits warning");
    }

    // Short RGB array + warning
    {
        CerrCapture cap;
        const auto c = cfg.getColor("colors.short_arr", defColor);
        const std::array<uint8_t, 3> expected{7, 8, 3};
        check(c == expected, "config: short RGB array fills missing components from default");
        check(cap.str().find("exactly 3 values") != std::string::npos, "config: short RGB array emits warning");
    }

    // Invalid RGB type + warning
    {
        CerrCapture cap;
        const auto c = cfg.getColor("colors.bad_type", defColor);
        check(c == defColor, "config: non-array RGB returns default");
        check(!cap.str().empty(), "config: non-array RGB emits warning");
    }

    // Invalid integer + warning
    {
        CerrCapture cap;
        check(cfg.getInt("raspi.bad_int", 77) == 77, "config: invalid int returns default");
        check(!cap.str().empty(), "config: invalid int emits warning");
    }

    // Unknown enum in getDeviceConfig() emits warning and falls back to default
    {
        CerrCapture cap;
        const auto devCfg = cfg.getDeviceConfig();
        check(devCfg.security_level == RealSenseID::DeviceConfig::SecurityLevel::Medium,
              "config: unknown security_level falls back to Medium");
        check(devCfg.max_spoofs == 2, "config: valid max_spoofs parsed");
        check(cap.str().find("unknown value") != std::string::npos,
              "config: unknown enum emits warning");
    }
}

void testPresenceTrigger()
{
    using Trigger = PresenceTrigger;
    using Action = Trigger::EdgeAction;
    using Outcome = Trigger::Outcome;
    using std::chrono::milliseconds;
    using std::chrono::seconds;
    const Trigger::TimePoint t0 = Trigger::Clock::now();

    {
        Trigger t;
        check(!t.pending(), "trigger: idle without edge");
        check(!t.onPoll(t0, true), "trigger: polling alone never starts an attempt");
        check(t.onEdge(t0) == Action::Start && t.pending() && t.readyAt() <= t0, "trigger: first edge starts immediately");
        // A short pulse is enough: the level may already be inactive again.
        check(t.begin(false) && !t.pending() && !t.isAutoRetry(), "trigger: short pulse still starts the attempt");
        check(!t.finish(t0, Outcome::Success, seconds(1)), "trigger: success without remembered edge");
        check(t.onEdge(t0 + milliseconds(999)) == Action::IgnoredAfterSuccess && !t.pending(),
              "trigger: edge right after success is ignored");
        check(!t.onPoll(t0 + seconds(60), true), "trigger: no automatic retry after success");
        check(t.onEdge(t0 + seconds(1)) == Action::Start, "trigger: new edge after the success guard starts");
    }
    {
        Trigger t;
        t.onEdge(t0);
        t.begin(true);
        check(t.onEdge(t0) == Action::QueuedDuringAuthentication, "trigger: edge during attempt is remembered");
        check(t.finish(t0, Outcome::Success, seconds(1)) && !t.pending(),
              "trigger: remembered edge is discarded after success (door opens once)");
    }
    {
        Trigger t;
        t.onEdge(t0);
        t.begin(true);
        t.finish(t0, Outcome::Other, seconds(5));
        check(!t.onPoll(t0 + seconds(6), true), "trigger: no automatic retry after forbidden/spoof");
        check(t.onEdge(t0 + seconds(2)) == Action::QueuedDuringLockout && t.pending() && t.readyAt() == t0 + seconds(5),
              "trigger: edge during lockout waits for its end");
        check(!t.begin(false) && !t.pending(), "trigger: remembered edge is dropped when nobody is there");
        t.onEdge(t0 + seconds(3));
        check(t.begin(true), "trigger: remembered edge starts when somebody is there");
    }
    {
        Trigger t;
        t.onEdge(t0);
        t.begin(true);
        t.finish(t0, Outcome::NoUsableFace, seconds(2));
        check(!t.onPoll(t0 + milliseconds(1999), true), "trigger: no automatic retry during lockout");
        Trigger::TimePoint now = t0 + seconds(2);
        int retries = 0;
        while (retries < 100 && t.onPoll(now, true)) {
            ++retries;
            check(!t.onPoll(now, true), "trigger: pending retry is not requested twice");
            check(t.begin(true) && t.isAutoRetry(), "trigger: automatic retry starts");
            t.finish(now, Outcome::NoUsableFace, seconds(2));
            now += seconds(2);
        }
        check(retries == Trigger::kMaxAutoRetries, "trigger: automatic retries are limited", std::to_string(retries));
        check(!t.onPoll(now + seconds(60), true), "trigger: exhausted retries stay off without a new edge");
        check(t.onEdge(now) == Action::Start && t.begin(true) && !t.isAutoRetry(), "trigger: new edge starts again");
        t.finish(now, Outcome::NoUsableFace, seconds(2));
        check(t.onPoll(now + seconds(2), true) && t.begin(true), "trigger: new edge resets the retry limit");
        t.onEdge(now + seconds(2));
        t.finish(now + seconds(2), Outcome::NoUsableFace, seconds(2));
        check(t.begin(true) && !t.isAutoRetry(), "trigger: edge remembered during an automatic retry counts as new person");
        t.finish(now + seconds(3), Outcome::NoUsableFace, seconds(2));
        check(!t.onPoll(now + seconds(5), false) && !t.onPoll(now + seconds(6), true),
              "trigger: leaving the sensor ends automatic retries");
    }
}

bool loadWeatherSection(Config& config, const std::string& content)
{
    const std::string path = "/tmp/smartdoor_weather_test_" + std::to_string(::getpid()) + ".toml";
    std::ofstream(path) << "[weather]\n" << content << "\n";
    std::string error;
    const bool loaded = config.loadFile(path, error);
    std::remove(path.c_str());
    return loaded;
}

void testWeatherPageTime()
{
    const std::vector<std::pair<std::string, double>> cases = {
        {"", 6.0}, {"weatherpagetime = 10", 10.0}, {"weatherpagetime = 2.5", 2.5}, {"weatherpagetime = \"8\"", 8.0},
        {"weatherpagetime = 2", 2.0}, {"weatherpagetime = 3600", 3600.0},
        // out of range or not a number: default
        {"weatherpagetime = 0", 6.0}, {"weatherpagetime = -5", 6.0}, {"weatherpagetime = 1.9", 6.0},
        {"weatherpagetime = 3601", 6.0}, {"weatherpagetime = nan", 6.0}, {"weatherpagetime = \"fast\"", 6.0}};
    for (const auto& [content, expected] : cases) {
        Config config;
        const bool loaded = loadWeatherSection(config, content);
        const double seconds = readWeatherPageSeconds(config);
        check(loaded && seconds == expected, "weather page time: '" + content + "'", std::to_string(seconds));
    }
}

void testGeoPoint()
{
    const auto near = [](const std::optional<GeoPoint>& p, double lat, double lon) {
        return p && std::fabs(p->latitude - lat) < 1e-4 && std::fabs(p->longitude - lon) < 1e-4;
    };
    check(near(parseGeoPoint("50.1109, 8.6821"), 50.1109, 8.6821), "location: decimal degrees");
    check(near(parseGeoPoint("50.1109° N, 8.6821° E"), 50.1109, 8.6821), "location: decimal degrees with letters");
    check(near(parseGeoPoint("50° 06′ 39″ N, 8° 40′ 56″ E"), 50.11083, 8.68222), "location: degrees, minutes, seconds");
    check(near(parseGeoPoint("50°6'39\"N 8°40'56\"O"), 50.11083, 8.68222), "location: plain quotes and German O for east");
    check(near(parseGeoPoint("50 6 39, 8 40 56"), 50.11083, 8.68222), "location: degrees, minutes, seconds without letters");
    check(near(parseGeoPoint("N 50.5 E 8.25"), 50.5, 8.25), "location: letters first");
    check(near(parseGeoPoint("8.25 E, 50.5 N"), 50.5, 8.25), "location: longitude first");
    check(near(parseGeoPoint("-33.8688, -70.5"), -33.8688, -70.5), "location: negative degrees");
    check(near(parseGeoPoint("33° 30′ S, 70° 15′ W"), -33.5, -70.25), "location: south and west");
    for (const char* text : {"", "Frankfurt", "50.1", "50.1, 8.6, 3", "91, 8", "50, 181", "50° 60′ N, 8° E", "50 N, 8 N",
                             "50 N", "-50 N, 8 E", "50.1.1, 8", "50,1109° N, 8,6821° E", "50 N 8 E 3", "nan, 8"}) {
        check(!parseGeoPoint(text), std::string("location: rejects '") + text + "'");
    }

    const auto fromToml = [](const std::string& value) -> std::optional<GeoPoint> {
        Config config;
        return loadWeatherSection(config, value) ? readWeatherLocation(config) : std::nullopt;
    };
    check(near(fromToml("weatherlocation = \"50.1° N, 8.6° E\""), 50.1, 8.6), "location: text in config");
    check(near(fromToml("weatherlocation = [50.1, 8]"), 50.1, 8.0), "location: array in config");
    for (const char* value : {"", "weatherlocation = 50.1", "weatherlocation = [50.1]", "weatherlocation = [50.1, 8.6, 1.0]",
                              "weatherlocation = [95.0, 8.6]", "weatherlocation = [\"a\", \"b\"]", "weatherlocation = [nan, 8.6]"}) {
        check(!fromToml(value), std::string("location: rejects config '") + value + "'");
    }
}

const char* const kWeatherAnswer = R"({"current":{"time":"2027-01-02T09:45","temperature_2m":-1.7,"weather_code":73,"wind_speed_10m":19.5,"is_day":0},
    "daily":{"time":["2027-01-02","2027-01-03"],"weather_code":[95,3],"temperature_2m_max":[4.2,-0.4],"temperature_2m_min":[0.9,-12.0],
    "precipitation_probability_max":[100,null],"wind_speed_10m_max":[25.2,113.5]}})";

void testWeatherReport()
{
    std::string error;
    const auto report = parseWeatherReport(kWeatherAnswer, error);
    check(report.has_value(), "weather: answer is parsed", error);
    if (report) {
        check(report->kind == WeatherKind::Snow && !report->isDay && report->temperature == -1.7 && report->windSpeed == 19.5,
              "weather: current values");
        check(report->days.size() == 2 && report->days[0].kind == WeatherKind::Thunderstorm && report->days[0].temperatureMax == 4.2 &&
                  report->days[1].temperatureMin == -12.0 && report->days[1].windMax == 113.5,
              "weather: daily values");
        check(report->days[0].precipitationProbability == 100 && !report->days[1].precipitationProbability,
              "weather: precipitation probability may be missing");
    }
    std::string reason;
    check(!parseWeatherReport(R"({"error":true,"reason":"Latitude must be in range"})", reason) && reason == "Latitude must be in range",
          "weather: reason of a rejected request", reason);
    for (const char* text : {"", "<html>", "{}", "[]", R"({"current":{"temperature_2m":null}})"}) {
        std::string problem;
        check(!parseWeatherReport(text, problem) && !problem.empty(), std::string("weather: rejects '") + text + "'");
    }
    std::string shorter = kWeatherAnswer;
    shorter.replace(shorter.find("[95,3]"), 6, "[95]");
    check(!parseWeatherReport(shorter, error), "weather: rejects incomplete days");

    const std::string url = weatherRequestUrl({50.110924, -8.682127});
    check(url.find("latitude=50.11&longitude=-8.68&") != std::string::npos, "weather: position in the request is rounded", url);
    check(weatherKindFromWmoCode(0) == WeatherKind::Clear && weatherKindFromWmoCode(2) == WeatherKind::PartlyCloudy &&
              weatherKindFromWmoCode(3) == WeatherKind::Overcast && weatherKindFromWmoCode(45) == WeatherKind::Fog &&
              weatherKindFromWmoCode(53) == WeatherKind::Drizzle && weatherKindFromWmoCode(81) == WeatherKind::Rain &&
              weatherKindFromWmoCode(82) == WeatherKind::HeavyRain && weatherKindFromWmoCode(86) == WeatherKind::Snow &&
              weatherKindFromWmoCode(99) == WeatherKind::Thunderstorm && weatherKindFromWmoCode(1234) == WeatherKind::Overcast,
          "weather: WMO codes");
}

// Canvas in memory that notices drawing outside of the allowed area.
class TestCanvas : public rgb_matrix::Canvas
{
public:
    TestCanvas(int width, int height) : width_(width), height_(height), pixels(static_cast<std::size_t>(width * height * 3)) {}
    int width() const override { return width_; }
    int height() const override { return height_; }
    void SetPixel(int x, int y, uint8_t red, uint8_t green, uint8_t blue) override
    {
        if (x < 0 || y < 0 || x >= width_ || y >= height_) {
            if (red || green || blue) {
                ++outside;
            }
            return;
        }
        const std::size_t index = static_cast<std::size_t>(y * width_ + x) * 3;
        pixels[index] = red;
        pixels[index + 1] = green;
        pixels[index + 2] = blue;
    }
    void Clear() override { Fill(0, 0, 0); }
    void Fill(uint8_t red, uint8_t green, uint8_t blue) override
    {
        for (std::size_t i = 0; i < pixels.size(); i += 3) {
            pixels[i] = red;
            pixels[i + 1] = green;
            pixels[i + 2] = blue;
        }
    }
    bool empty(int left, int top, int right, int bottom) const
    {
        for (int y = top; y < bottom; ++y) {
            for (int x = left * 3; x < right * 3; ++x) {
                if (pixels[static_cast<std::size_t>(y * width_ * 3 + x)] != 0) {
                    return false;
                }
            }
        }
        return true;
    }

private:
    int width_;
    int height_;

public:
    std::vector<uint8_t> pixels;
    int outside = 0;
};

void testWeatherView()
{
    rgb_matrix::Font large;
    rgb_matrix::Font small;
    if (!large.LoadFont("fonts/6x12.bdf") || !small.LoadFont("fonts/4x6.bdf")) {
        check(false, "weather view: fonts are loaded (run from the project directory)");
        return;
    }
    const WeatherView view(large, small, kDefaultWeatherPageSeconds);
    check(WeatherView::fits(32, 64) && WeatherView::fits(64, 32) && !WeatherView::fits(32, 32), "weather view: supported sizes");

    std::tm noon{};
    noon.tm_year = 127;
    noon.tm_mday = 2;
    noon.tm_hour = 12;
    for (int kind = 0; kind <= static_cast<int>(WeatherKind::Thunderstorm); ++kind) {
        for (const bool day : {true, false}) {
            WeatherReport report;
            report.kind = static_cast<WeatherKind>(kind);
            report.isDay = day;
            report.temperature = -12.4;
            report.windSpeed = kind * 15.0;
            report.days.push_back({"2027-01-02", report.kind, -10.0, -15.0, 120.0, 100});
            for (const bool portrait : {true, false}) {
                TestCanvas canvas(portrait ? 32 : 64, portrait ? 64 : 32);
                std::vector<uint8_t> previous;
                int longestPause = 0;
                int pause = 0;
                bool clockFree = true;
                const int frames = portrait ? 200 : 40;
                const double frameTime = portrait ? 0.1 : 0.5; // 20 s, both pages
                for (int frame = 0; frame < frames; ++frame) {
                    canvas.Clear();
                    view.draw(canvas, report, noon, 1.0e6 + frame * frameTime, true);
                    clockFree = clockFree && canvas.empty(0, 0, 32, 22);
                    pause = canvas.pixels == previous ? pause + 1 : 0;
                    longestPause = std::max(longestPause, pause);
                    previous = canvas.pixels;
                }
                const std::string name = "weather view: kind " + std::to_string(kind) + (day ? " day" : " night") + (portrait ? " portrait" : " landscape");
                check(longestPause <= 1, name + " keeps moving", std::to_string(longestPause) + " equal frames");
                check(canvas.outside == 0 && clockFree, name + " stays in its area", std::to_string(canvas.outside) + " pixels outside");
            }
        }
    }

    // The forecast page shows the day that matters: today, and the next day in the evening.
    WeatherReport report;
    report.days.push_back({"2026-12-31", WeatherKind::Clear, 20.0, 10.0, 5.0, std::nullopt});
    report.days.push_back({"2027-01-01", WeatherKind::Snow, -5.0, -9.0, 5.0, std::nullopt});
    const auto frameAt = [&](int month, int dayOfMonth, int hour, double seconds) {
        std::tm time{};
        time.tm_year = month == 11 ? 126 : 127;
        time.tm_mon = month;
        time.tm_mday = dayOfMonth;
        time.tm_hour = hour;
        TestCanvas canvas(32, 64);
        view.draw(canvas, report, time, seconds, false);
        return canvas.pixels;
    };
    check(frameAt(11, 31, 19, 8.0) != frameAt(11, 31, 20, 8.0), "weather view: next day from 20:00 on");
    check(frameAt(11, 31, 20, 8.0) == frameAt(0, 1, 8, 8.0), "weather view: next day across the turn of the year");
    check(frameAt(0, 1, 21, 8.0) == frameAt(0, 2, 8, 8.0), "weather view: only the current weather without a matching day");

    // The label tells the page. Measure when it changes for the first time.
    report.days[0].date = "2027-01-02";
    for (const double pageSeconds : {6.0, 2.0, 15.0}) {
        const WeatherView timed(large, small, pageSeconds);
        const auto label = [&](double seconds) {
            TestCanvas canvas(32, 64);
            timed.draw(canvas, report, noon, seconds, true);
            std::vector<bool> lit;
            for (std::size_t i = 23 * 32 * 3; i < 31 * 32 * 3; ++i) {
                lit.push_back(canvas.pixels[i] != 0);
            }
            return lit;
        };
        const auto current = label(pageSeconds * 0.5);
        check(current == label(pageSeconds - 0.3) && current != label(pageSeconds + 0.3) &&
                  label(pageSeconds + 0.3) == label(2.0 * pageSeconds - 0.3) && current == label(2.0 * pageSeconds + 0.3),
              "weather view: page changes after " + std::to_string(static_cast<int>(pageSeconds)) + " s");
    }

    TestCanvas waiting(32, 64);
    view.draw(waiting, std::nullopt, noon, 1.0, true);
    const auto first = waiting.pixels;
    waiting.Clear();
    view.draw(waiting, std::nullopt, noon, 1.3, true);
    check(first != waiting.pixels && waiting.outside == 0, "weather view: waiting animation moves");
}

} // namespace

int main()
{
    testSolar();
    testConfig();
    testPresenceTrigger();
    testGeoPoint();
    testWeatherReport();
    testWeatherPageTime();
    testWeatherView();
    if (g_failures > 0) {
        std::cerr << g_failures << " test(s) FAILED" << std::endl;
        return 1;
    }
    std::cout << "All unit tests passed." << std::endl;
    return 0;
}
