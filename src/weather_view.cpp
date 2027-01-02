#include "weather_view.hpp"

/**
 * @file weather_view.cpp
 * @brief Animated weather scenes and the layout of the weather block.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kFadeSeconds = 0.4;
constexpr double kDefaultWind = 10.0; // km/h, moves the clouds when the wind is not known
constexpr int kW = WeatherView::kWidth;
constexpr int kH = WeatherView::kSceneHeight;

struct Rgb
{
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
};

Rgb mix(const Rgb& a, const Rgb& b, double t)
{
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

double clamp01(double value)
{
    return std::max(0.0, std::min(1.0, value));
}

// Remainder that is never negative.
double wrap(double value, double range)
{
    const double rest = std::fmod(value, range);
    return rest < 0.0 ? rest + range : rest;
}

// Repeatable pseudo random number in [0, 1).
double noise(std::uint32_t a, std::uint32_t b = 0)
{
    std::uint32_t h = a * 374761393u + b * 668265263u + 1274126177u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return h / 4294967296.0;
}

// Off-screen picture of the scene. Shapes are blended with their coverage, which gives them soft
// edges and lets them move by less than one pixel per frame.
class Scene
{
public:
    void fill(const Rgb& top, const Rgb& bottom)
    {
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                at(x, y) = mix(top, bottom, static_cast<double>(y) / (kH - 1));
            }
        }
    }

    void blend(int x, int y, const Rgb& color, double coverage)
    {
        if (x >= 0 && x < kW && y >= 0 && y < kH && coverage > 0.0) {
            at(x, y) = mix(at(x, y), color, clamp01(coverage));
        }
    }

    // A point of one pixel in size at any position.
    void point(double x, double y, const Rgb& color, double strength = 1.0)
    {
        const int left = static_cast<int>(std::floor(x));
        const int top = static_cast<int>(std::floor(y));
        const double fx = x - left;
        const double fy = y - top;
        blend(left, top, color, strength * (1.0 - fx) * (1.0 - fy));
        blend(left + 1, top, color, strength * fx * (1.0 - fy));
        blend(left, top + 1, color, strength * (1.0 - fx) * fy);
        blend(left + 1, top + 1, color, strength * fx * fy);
    }

    void copyTo(rgb_matrix::Canvas& canvas, int left, int top, double brightness) const
    {
        const auto toByte = [brightness](double value) {
            return static_cast<std::uint8_t>(std::lround(std::max(0.0, std::min(255.0, value * brightness))));
        };
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const Rgb& color = pixels_[static_cast<std::size_t>(y * kW + x)];
                canvas.SetPixel(left + x, top + y, toByte(color.r), toByte(color.g), toByte(color.b));
            }
        }
    }

private:
    Rgb& at(int x, int y) { return pixels_[static_cast<std::size_t>(y * kW + x)]; }

    std::array<Rgb, static_cast<std::size_t>(kW * kH)> pixels_{};
};

void drawSun(Scene& scene, double cx, double cy, double radius, double seconds)
{
    const Rgb core{255, 225, 60};
    const Rgb rim{255, 140, 0};
    const double rayLength = 2.6 + 0.7 * std::sin(seconds * 2.2);
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const double dx = x - cx;
            const double dy = y - cy;
            const double distance = std::hypot(dx, dy);
            // Eight turning rays
            const double sector = kPi / 4.0;
            const double angle = wrap(std::atan2(dy, dx) + seconds * 0.35, sector) - sector / 2.0;
            const double besideRay = std::abs(std::sin(angle)) * distance;
            const double start = radius + 1.3;
            const double ray = clamp01(1.0 - besideRay) * clamp01(distance - start + 0.5) * clamp01(start + rayLength - distance + 0.5);
            scene.blend(x, y, {255, 170, 0}, ray);
            scene.blend(x, y, mix(core, rim, clamp01(distance / radius)), radius - distance + 0.5);
        }
    }
}

void drawMoon(Scene& scene, double cx, double cy, double radius)
{
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const double disc = clamp01(radius - std::hypot(x - cx, y - cy) + 0.5);
            const double shadow = clamp01(radius * 0.95 - std::hypot(x - cx - radius * 0.6, y - cy + radius * 0.35) + 0.5);
            scene.blend(x, y, {255, 235, 170}, disc * (1.0 - shadow));
        }
    }
}

void drawStars(Scene& scene, double seconds)
{
    constexpr int kStars = 10;
    for (std::uint32_t i = 0; i < kStars; ++i) {
        const int x = static_cast<int>((i + noise(i, 1)) * kW / kStars);
        const int y = static_cast<int>(noise(i, 2) * (kH - 2));
        const double twinkle = 0.55 + 0.45 * std::sin(seconds * (1.2 + 2.0 * noise(i, 3)) + 6.3 * noise(i, 4));
        const Rgb color = mix({150, 190, 255}, {255, 225, 170}, noise(i, 5));
        scene.blend(x, y, color, twinkle);
    }
    // A shooting star every few seconds
    constexpr double kEvery = 7.0;
    const double phase = wrap(seconds, kEvery);
    if (phase < 0.8) {
        const auto round = static_cast<std::uint32_t>(seconds / kEvery);
        const double startX = 2.0 + 12.0 * noise(round, 6);
        for (int tail = 0; tail < 6; ++tail) {
            const double way = phase * 24.0 - tail * 0.8;
            if (way > 0.0) {
                scene.point(startX + way, 1.0 + way * 0.45, {255, 255, 255}, (1.0 - tail / 6.0) * (1.0 - phase / 0.8));
            }
        }
    }
}

struct CloudColors
{
    Rgb top;
    Rgb bottom;
};

constexpr CloudColors kWhiteCloud{{235, 242, 255}, {130, 150, 190}};
constexpr CloudColors kGrayCloud{{150, 160, 180}, {70, 80, 105}};
constexpr CloudColors kBackCloud{{95, 105, 130}, {48, 56, 78}};
constexpr CloudColors kStormCloud{{105, 90, 140}, {45, 35, 75}};

// About 17 x 9 pixels at size 1.
void drawCloud(Scene& scene, double cx, double cy, double size, const CloudColors& colors)
{
    static constexpr double kPuffs[][3] = {{-5.0, 1.4, 3.1}, {-1.2, -0.9, 4.0}, {3.6, 0.4, 3.6}, {6.0, 2.0, 2.5}};
    const double base = 4.3 * size;
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const double dx = x - cx;
            const double dy = y - cy;
            double coverage = 0.0;
            for (const auto& puff : kPuffs) {
                coverage = std::max(coverage, puff[2] * size - std::hypot(dx - puff[0] * size, dy - puff[1] * size) + 0.5);
            }
            coverage = clamp01(coverage) * clamp01(base - dy + 0.5); // flat bottom
            scene.blend(x, y, mix(colors.top, colors.bottom, clamp01((dy + 3.5 * size) / (7.0 * size))), coverage);
        }
    }
}

double cloudSpeed(double windSpeed)
{
    return 1.2 + std::min(windSpeed, 80.0) / 12.0; // pixels per second
}

// A cloud that leaves on one side and comes back on the other one.
void drawDriftingCloud(Scene& scene, double offset, double y, double size, double speed, double seconds, const CloudColors& colors)
{
    const double range = kW + 20.0 * size;
    drawCloud(scene, wrap(offset + speed * seconds, range) - 10.0 * size, y, size, colors);
}

// Closed cloud cover at the top of the scene, moving with the wind.
void drawCloudCover(Scene& scene, double windSpeed, double seconds, const CloudColors& front)
{
    const double speed = cloudSpeed(windSpeed);
    drawDriftingCloud(scene, 0.0, 2.5, 0.9, speed * 0.5, seconds, kBackCloud);
    drawDriftingCloud(scene, 25.0, 2.0, 0.9, speed * 0.5, seconds, kBackCloud);
    drawCloud(scene, 9.0 + 1.5 * std::sin(seconds * 0.5), 4.0, 0.95, front);
    drawCloud(scene, 23.0 + 1.5 * std::sin(seconds * 0.4 + 1.0), 3.6, 0.95, front);
}

void drawRain(Scene& scene, int drops, double speed, double length, double windSpeed, double seconds)
{
    constexpr double kTop = 7.5;
    const double slant = std::min(windSpeed, 60.0) / 75.0; // sideways pixels per pixel of fall
    const double way = kH - kTop + length + 2.0;
    for (int i = 0; i < drops; ++i) {
        const auto id = static_cast<std::uint32_t>(i);
        const double fall = seconds * speed * (0.85 + 0.3 * noise(id, 11)) + way * noise(id, 12);
        const auto round = static_cast<std::uint32_t>(fall / way);
        const double y = kTop + wrap(fall, way); // lower end of the drop
        const double startX = (i + noise(id, round + 13)) * kW / drops;
        const Rgb color = mix({40, 110, 255}, {110, 205, 255}, noise(id, 14));
        for (int row = static_cast<int>(kTop); row < kH; ++row) {
            const double inRow = std::min(y, row + 1.0) - std::max(y - length, static_cast<double>(row));
            if (inRow > 0.0) {
                const int x = static_cast<int>(wrap(startX + slant * (row - kTop), kW));
                scene.blend(x, row, color, std::min(1.0, inRow));
            }
        }
        if (y > kH && y < kH + 1.5) { // splash
            const int x = static_cast<int>(wrap(startX + slant * (kH - kTop), kW));
            scene.blend(x - 1, kH - 1, color, 0.6);
            scene.blend(x + 1, kH - 1, color, 0.6);
        }
    }
}

void drawSnow(Scene& scene, double windSpeed, double seconds)
{
    constexpr int kFlakes = 16;
    constexpr double kTop = 6.0;
    constexpr double kWay = kH - kTop + 1.0;
    const double drift = std::min(windSpeed, 60.0) / 12.0;
    for (int i = 0; i < kFlakes; ++i) {
        const auto id = static_cast<std::uint32_t>(i);
        const double speed = 2.6 + 2.2 * noise(id, 21);
        const double y = kTop + wrap(seconds * speed + kWay * noise(id, 22), kWay);
        const double sway = 1.3 * std::sin(seconds * (0.9 + noise(id, 23)) + 6.3 * noise(id, 24));
        const double x = wrap((i + 0.5) * kW / kFlakes + sway + drift * seconds, kW);
        scene.point(x, y, mix({255, 255, 255}, {150, 205, 255}, noise(id, 25)));
    }
    for (int x = 0; x < kW; ++x) { // snow on the ground
        const double depth = 1.3 + 0.5 * std::sin(x * 0.45) + 0.3 * std::sin(x * 0.9 + 2.0);
        scene.blend(x, kH - 1, {215, 230, 255}, depth);
        scene.blend(x, kH - 2, {190, 210, 245}, depth - 1.0);
    }
}

void drawLightning(Scene& scene, double seconds)
{
    // One bolt every few seconds. It fades out instead of flickering.
    constexpr double kEvery = 4.5;
    constexpr double kVisible = 0.7;
    const double phase = wrap(seconds, kEvery);
    if (phase > kVisible) {
        return;
    }
    const double strength = 1.0 - phase / kVisible;
    const int x = 7 + static_cast<int>(18.0 * noise(static_cast<std::uint32_t>(seconds / kEvery), 31));
    for (int row = 0; row < kH; ++row) {
        for (int column = 0; column < kW; ++column) {
            scene.blend(column, row, {150, 130, 255}, 0.25 * strength * clamp01(1.0 - std::abs(column - x) / 14.0));
        }
    }
    static constexpr int kBolt[][2] = {{2, 7}, {1, 8}, {0, 9}, {-1, 10}, {0, 10}, {1, 10}, {2, 10}, {1, 11}, {0, 12}, {-1, 13}, {-2, 14}, {-3, 15}};
    for (const auto& pixel : kBolt) {
        scene.blend(x + pixel[0], pixel[1], {255, 240, 90}, strength);
        scene.blend(x + pixel[0] + 1, pixel[1], {255, 190, 20}, strength * 0.7);
    }
}

void drawFog(Scene& scene, double seconds)
{
    static constexpr double kBands[][3] = {{5.0, 1.6, 0.0}, {9.0, -1.1, 2.0}, {13.0, 2.0, 4.0}, {16.5, -1.5, 1.0}}; // row, speed, phase
    for (const auto& band : kBands) {
        for (int x = 0; x < kW; ++x) {
            const double position = x - band[1] * seconds;
            const double center = band[0] + 0.9 * std::sin(position * 0.25 + band[2]);
            const double density = 0.55 + 0.35 * std::sin(position * 0.38 + band[2] * 2.0);
            for (int y = 0; y < kH; ++y) {
                scene.blend(x, y, {165, 180, 200}, density * clamp01(1.9 - std::abs(y - center)));
            }
        }
    }
}

rgb_matrix::Color toColor(const Rgb& color, double brightness)
{
    const auto toByte = [brightness](double value) { return static_cast<std::uint8_t>(std::lround(clamp01(value * brightness / 255.0) * 255.0)); };
    return rgb_matrix::Color(toByte(color.r), toByte(color.g), toByte(color.b));
}

// Blue for frost, then cyan, green, yellow and red for hot.
Rgb temperatureColor(double celsius)
{
    static constexpr double kSteps[] = {-10.0, 0.0, 10.0, 20.0, 28.0, 35.0};
    static constexpr Rgb kColors[] = {{70, 90, 255}, {60, 190, 255}, {40, 235, 170}, {190, 240, 40}, {255, 150, 0}, {255, 30, 10}};
    constexpr std::size_t kCount = std::size(kSteps);
    if (celsius <= kSteps[0]) {
        return kColors[0];
    }
    for (std::size_t i = 1; i < kCount; ++i) {
        if (celsius < kSteps[i]) {
            return mix(kColors[i - 1], kColors[i], (celsius - kSteps[i - 1]) / (kSteps[i] - kSteps[i - 1]));
        }
    }
    return kColors[kCount - 1];
}

std::string wholeNumber(double value)
{
    return std::to_string(std::lround(value)); // never "-0"
}

int textWidth(const rgb_matrix::Font& font, const std::string& text)
{
    int width = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if ((c & 0xC0) != 0x80) { // count UTF-8 characters, both fonts have a fixed width
            width += font.CharacterWidth('0');
        }
    }
    return width;
}

const std::string kDegree = "\u00B0";

struct TextPart
{
    std::string text;
    Rgb color;
};

// Draws the parts as one centered line. Returns false (and draws nothing) when it is too wide.
bool drawCentered(rgb_matrix::Canvas& canvas, const rgb_matrix::Font& font, int left, int baseline,
                  const std::vector<TextPart>& parts, double brightness)
{
    int width = -1; // the last column of a character is empty
    for (const TextPart& part : parts) {
        width += textWidth(font, part.text);
    }
    if (width > kW) {
        return false;
    }
    int x = left + (kW - width) / 2;
    for (const TextPart& part : parts) {
        // The degree sign of the large font is higher than the digits and would reach into the scene.
        const int lower = part.text == kDegree ? 2 : 0;
        x += rgb_matrix::DrawText(&canvas, font, x, baseline + lower, toColor(part.color, brightness), nullptr, part.text.c_str(), 0);
    }
    return true;
}

constexpr int kIconWidth = 8;

// Three streaks blowing to the right, faster in strong wind.
void drawWindIcon(rgb_matrix::Canvas& canvas, int left, int top, double windSpeed, double seconds, double brightness)
{
    static constexpr int kRows[] = {0, 2, 4};
    static constexpr int kLengths[] = {4, 6, 3};
    const double speed = 3.0 + std::min(windSpeed, 80.0) / 5.0;
    for (int i = 0; i < 3; ++i) {
        const double head = wrap(seconds * speed + i * 3.0, kIconWidth + 2.0);
        for (int x = 0; x < kIconWidth - 1; ++x) {
            const double behind = wrap(head - x, kIconWidth + 2.0);
            const double strength = behind < kLengths[i] ? 1.0 - behind / (kLengths[i] + 1.0) : 0.12;
            const rgb_matrix::Color color = toColor({120, 230, 255}, brightness * strength);
            canvas.SetPixel(left + x, top + kRows[i], color.r, color.g, color.b);
        }
    }
}

// A drop that falls through a space of five rows again and again.
void drawDropIcon(rgb_matrix::Canvas& canvas, int left, int top, double seconds, double brightness)
{
    static constexpr const char* kDrop[] = {"..#..", ".###.", "#####", "#####", ".###."};
    const double fill = wrap(seconds * 0.8, 1.5); // fills up from the bottom
    for (int y = 0; y < 5; ++y) {
        for (int x = 0; x < 5; ++x) {
            if (kDrop[y][x] == '#') {
                const double level = clamp01((fill * 6.0 - (4 - y)));
                const rgb_matrix::Color color = toColor(mix({25, 75, 190}, {110, 205, 255}, level), brightness);
                canvas.SetPixel(left + x, top + y, color.r, color.g, color.b);
            }
        }
    }
}

const DailyForecast* findDay(const WeatherReport& report, std::tm day, int offset)
{
    day.tm_mday += offset;
    day.tm_hour = 12; // stay away from the change of summer time
    day.tm_isdst = -1;
    std::mktime(&day);
    char date[16];
    std::strftime(date, sizeof(date), "%Y-%m-%d", &day);
    for (const DailyForecast& forecast : report.days) {
        if (forecast.date == date) {
            return &forecast;
        }
    }
    return nullptr;
}

std::string millimeters(double value)
{
    const long tenths = std::lround(value * 10.0);
    if (tenths == 0 || tenths >= 100) {
        return wholeNumber(value) + "mm";
    }
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "mm";
}

// A value of the last line, with its icon.
struct Detail
{
    bool precipitation; // otherwise wind
    std::string text;
};

struct Page
{
    const char* label;
    const DailyForecast* forecast; // nullptr: current weather
};
} // namespace

WeatherView::WeatherView(const rgb_matrix::Font& large, const rgb_matrix::Font& small, double pageSeconds)
    : large_(large), small_(small), pageSeconds_(pageSeconds)
{
}

bool WeatherView::fits(int canvasWidth, int canvasHeight)
{
    return (canvasWidth >= kWidth && canvasHeight >= 64) || (canvasWidth >= 2 * kWidth && canvasHeight >= 32);
}

void WeatherView::drawScene(rgb_matrix::Canvas& canvas, int left, int top, WeatherKind kind, bool isDay,
                            double windSpeed, double seconds, double brightness)
{
    Scene scene;
    const double speed = cloudSpeed(windSpeed);
    const auto fillSky = [&scene, isDay](const Rgb& dayTop, const Rgb& dayBottom) {
        if (isDay) {
            scene.fill(dayTop, dayBottom);
        } else {
            scene.fill({0, 0, 14}, {6, 8, 42});
        }
    };

    switch (kind) {
    case WeatherKind::Clear:
        fillSky({0, 50, 130}, {20, 105, 190});
        if (isDay) {
            drawSun(scene, 15.5, 8.5, 4.2, seconds);
        } else {
            drawStars(scene, seconds);
            drawMoon(scene, 15.0, 8.5, 5.5);
        }
        break;
    case WeatherKind::PartlyCloudy:
        fillSky({0, 50, 130}, {20, 105, 190});
        if (isDay) {
            drawSun(scene, 20.0, 7.0, 3.6, seconds);
        } else {
            drawStars(scene, seconds);
            drawMoon(scene, 21.0, 6.5, 4.8);
        }
        drawDriftingCloud(scene, 8.0, 4.0, 0.5, speed * 0.6, seconds, kWhiteCloud);
        drawCloud(scene, 11.5 + 3.5 * std::sin(seconds * 0.15 * speed), 12.0, 0.95, kWhiteCloud);
        break;
    case WeatherKind::Overcast:
        fillSky({28, 40, 62}, {48, 64, 90});
        drawDriftingCloud(scene, 2.0, 4.0, 0.9, speed * 0.5, seconds, kBackCloud);
        drawDriftingCloud(scene, 27.0, 5.0, 0.8, speed * 0.5, seconds, kBackCloud);
        drawDriftingCloud(scene, 12.0, 8.5, 1.0, speed * 0.8, seconds, kGrayCloud);
        drawDriftingCloud(scene, 0.0, 12.5, 0.9, speed, seconds, kWhiteCloud);
        drawDriftingCloud(scene, 26.0, 13.0, 0.8, speed, seconds, kGrayCloud);
        break;
    case WeatherKind::Fog:
        fillSky({35, 42, 52}, {55, 62, 72});
        if (isDay) {
            drawSun(scene, 16.0, 6.0, 3.2, seconds);
        } else {
            drawMoon(scene, 16.0, 6.0, 4.0);
        }
        drawFog(scene, seconds);
        break;
    case WeatherKind::Drizzle:
        fillSky({18, 30, 52}, {24, 42, 70});
        drawRain(scene, 9, 9.0, 1.2, windSpeed, seconds);
        drawCloudCover(scene, windSpeed, seconds, kWhiteCloud);
        break;
    case WeatherKind::Rain:
        fillSky({10, 20, 42}, {14, 30, 58});
        drawRain(scene, 13, 15.0, 2.6, windSpeed, seconds);
        drawCloudCover(scene, windSpeed, seconds, kGrayCloud);
        break;
    case WeatherKind::HeavyRain:
        fillSky({6, 12, 30}, {10, 22, 46});
        drawRain(scene, 22, 21.0, 3.6, windSpeed, seconds);
        drawCloudCover(scene, windSpeed, seconds, kBackCloud);
        break;
    case WeatherKind::Snow:
        fillSky({14, 24, 50}, {30, 46, 80});
        drawSnow(scene, windSpeed, seconds);
        drawCloudCover(scene, windSpeed, seconds, kWhiteCloud);
        break;
    case WeatherKind::Thunderstorm:
        fillSky({8, 4, 26}, {16, 10, 42});
        drawRain(scene, 14, 19.0, 3.0, windSpeed, seconds);
        drawLightning(scene, seconds);
        drawCloudCover(scene, windSpeed, seconds, kStormCloud);
        break;
    }
    scene.copyTo(canvas, left, top, brightness);
}

void WeatherView::draw(rgb_matrix::Canvas& canvas, const std::optional<WeatherReport>& report, const std::tm& now,
                       double seconds, bool showLabel) const
{
    const bool portrait = canvas.height() >= 64;
    const int left = portrait ? 0 : kWidth;
    const int top = portrait ? 31 : 0;
    const int temperatureLine = top + kSceneHeight + 8; // baselines
    const int detailLine = portrait ? 64 : 32;
    constexpr int kLabelLine = 29; // same line as the user name
    const Rgb labelColor{170, 190, 215};

    const auto drawLabel = [&](const char* text, double brightness) {
        if (showLabel) {
            rgb_matrix::DrawText(&canvas, small_, 0, kLabelLine, toColor(labelColor, brightness), nullptr, text, 0);
        }
    };

    if (!report) {
        drawLabel("Loading", 0.6);
        for (int i = 0; i < 3; ++i) { // three waving dots
            const double level = 0.5 + 0.5 * std::sin(seconds * 4.0 - i * 1.1);
            const rgb_matrix::Color color = toColor({90, 170, 255}, 0.2 + 0.8 * level);
            const int x = left + 9 + i * 6;
            const int y = top + 10 - static_cast<int>(std::lround(2.0 * level));
            for (int p = 0; p < 4; ++p) {
                canvas.SetPixel(x + p % 2, y + p / 2, color.r, color.g, color.b);
            }
        }
        return;
    }

    std::vector<Page> pages{{"Now", nullptr}};
    if (const DailyForecast* today = findDay(*report, now, 0)) {
        pages.push_back({"Today", today});
    }
    if (const DailyForecast* tomorrow = findDay(*report, now, 1)) {
        pages.push_back({"Tomorrow", tomorrow});
    }
    const double position = wrap(seconds, pageSeconds_ * static_cast<double>(pages.size()));
    const std::size_t index = std::min(static_cast<std::size_t>(position / pageSeconds_), pages.size() - 1);
    const double inPage = position - pageSeconds_ * static_cast<double>(index);
    const double fade = pages.size() == 1 ? 1.0 : clamp01(std::min(inPage, pageSeconds_ - inPage) / kFadeSeconds);
    const DailyForecast* forecast = pages[index].forecast;

    const std::optional<double> wind = forecast == nullptr ? report->windSpeed : forecast->windMax;
    const std::optional<double> precipitation = forecast == nullptr ? report->precipitation : forecast->precipitation;
    const double sceneWind = wind.value_or(kDefaultWind);
    std::vector<Detail> details; // shown in turn
    if (forecast != nullptr && forecast->precipitationProbability) {
        details.push_back({true, std::to_string(*forecast->precipitationProbability) + "%"});
    } else if (precipitation) {
        details.push_back({true, millimeters(*precipitation)});
    }
    if (wind) {
        details.push_back({false, wholeNumber(*wind) + "km/h"});
    }
    drawLabel(pages[index].label, fade);
    if (forecast == nullptr) {
        drawScene(canvas, left, top, report->kind, report->isDay, sceneWind, seconds, fade);
        const Rgb color = temperatureColor(report->temperature);
        const std::string degrees = wholeNumber(report->temperature);
        drawCentered(canvas, large_, left, temperatureLine, {{degrees, color}, {kDegree, color}, {"C", color}}, fade);
    } else {
        drawScene(canvas, left, top, forecast->kind, true, sceneWind, seconds, fade);
        const std::string high = wholeNumber(forecast->temperatureMax);
        const std::string low = wholeNumber(forecast->temperatureMin);
        const Rgb highColor = temperatureColor(forecast->temperatureMax);
        const Rgb lowColor = temperatureColor(forecast->temperatureMin);
        // Highest / lowest temperature in the largest font that fits
        drawCentered(canvas, large_, left, temperatureLine, {{high, highColor}, {"/", labelColor}, {low, lowColor}, {kDegree, lowColor}}, fade) ||
            drawCentered(canvas, large_, left, temperatureLine, {{high, highColor}, {"/", labelColor}, {low, lowColor}}, fade) ||
            drawCentered(canvas, small_, left, temperatureLine - 1, {{high, highColor}, {"/", labelColor}, {low, lowColor}}, fade);
    }

    if (details.empty()) {
        return;
    }
    const auto turn = static_cast<std::size_t>(inPage / pageSeconds_ * static_cast<double>(details.size()));
    const Detail& detail = details[std::min(turn, details.size() - 1)];
    const int width = kIconWidth + textWidth(small_, detail.text) - 1;
    int x = left + (kWidth - width) / 2;
    if (width <= kWidth) {
        if (detail.precipitation) {
            drawDropIcon(canvas, x + 1, detailLine - 6, seconds, fade);
        } else {
            drawWindIcon(canvas, x, detailLine - 6, sceneWind, seconds, fade);
        }
        x += kIconWidth;
    } else {
        x += kIconWidth / 2; // three digits: no space for the icon
    }
    rgb_matrix::DrawText(&canvas, small_, x, detailLine - 1, toColor({120, 230, 255}, fade), nullptr, detail.text.c_str(), 0);
}
