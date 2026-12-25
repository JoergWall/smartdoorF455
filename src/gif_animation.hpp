#pragma once

/**
 * @file gif_animation.hpp
 * @brief Pre-decoded animated GIF frames for the RGB LED matrix.
 */

#include <cstdint>
#include <string>
#include <vector>

/**
 * @brief One fully composited animation frame, scaled to the target canvas.
 */
struct GifFrame
{
    std::vector<uint8_t> rgb; // width * height * 3, row-major
    int delayMs = 100;
};

/**
 * @brief Animated GIF decoded once at startup and kept in memory for instant playback.
 */
struct GifAnimation
{
    int width = 0;
    int height = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
    std::size_t sourceFrames = 0;
    int totalDurationMs = 0;
    std::string path;
    std::vector<GifFrame> frames;

    bool empty() const { return frames.empty(); }
};

/**
 * @brief Resolve a configured asset path.
 *
 * Relative paths are tried as given (relative to the working directory), then relative to the
 * parent directory (so "gif/x.gif" works when started from bin/), then relative to the
 * executable directory and its parent.
 */
std::string resolveAssetPath(const std::string& path);

/**
 * @brief Decode an animated GIF, composite all frames (disposal methods, transparency)
 *        and scale them to fit targetWidth x targetHeight (aspect ratio preserved, centered).
 * @return true on success; on failure @p error contains the reason and @p out is empty.
 */
bool loadGifAnimation(const std::string& path, int targetWidth, int targetHeight, GifAnimation& out, std::string& error);
