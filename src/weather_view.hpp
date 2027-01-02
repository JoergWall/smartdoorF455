#pragma once

/**
 * @file weather_view.hpp
 * @brief Draws the weather block of the idle display: an animated scene, temperature and wind.
 *
 * All animations are computed from the elapsed time, so there is no state to keep and no image
 * file to load. The block is 32 pixels wide and is placed below the clock (portrait, 32x64) or to
 * the right of it (landscape, 64x32).
 */

#include <ctime>
#include <optional>

#include "canvas.h"
#include "graphics.h"
#include "weather.hpp"

class WeatherView
{
public:
    static constexpr int kWidth = 32;
    static constexpr int kSceneHeight = 18;

    /**
     * @param large Font for the temperature (6x12).
     * @param small Font for the label and the details (4x6).
     * @param pageSeconds Time until the current weather and the forecast change places.
     */
    WeatherView(const rgb_matrix::Font& large, const rgb_matrix::Font& small, double pageSeconds);

    /** @brief Whether the clock and the weather block fit on a canvas of this size. */
    static bool fits(int canvasWidth, int canvasHeight);

    /**
     * @brief Draw the block. It alternates between the current weather and the forecast.
     * @param report Weather to show; without one, a waiting animation is drawn.
     * @param now Local time; selects the day of the forecast (from 20:00 on, the next day).
     * @param seconds Elapsed time that drives the animations.
     * @param showLabel Draw "Current", "Today" or "Tomorrow". Off while a user name takes this line.
     */
    void draw(rgb_matrix::Canvas& canvas, const std::optional<WeatherReport>& report, const std::tm& now,
              double seconds, bool showLabel) const;

    /** @brief Draw only the animation for a kind of weather, with its top left corner at (left, top). */
    static void drawScene(rgb_matrix::Canvas& canvas, int left, int top, WeatherKind kind, bool isDay,
                          double windSpeed, double seconds, double brightness = 1.0);

private:
    const rgb_matrix::Font& large_;
    const rgb_matrix::Font& small_;
    double pageSeconds_;
};
