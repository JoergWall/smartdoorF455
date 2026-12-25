#include "gif_animation.hpp"

/**
 * @file gif_animation.cpp
 * @brief GIF decoding via GraphicsMagick (coalesced frames, per-frame delays) and scaling via OpenCV.
 */

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <mutex>

#include <GraphicsMagick/Magick++.h>
#include <opencv2/opencv.hpp>

namespace {

std::once_flag g_magickInit;

bool existsFile(const std::filesystem::path& p)
{
    std::error_code ec;
    return !p.empty() && std::filesystem::is_regular_file(p, ec) && !ec;
}

} // namespace

std::string resolveAssetPath(const std::string& path)
{
    if (path.empty()) {
        return {};
    }
    const std::filesystem::path given(path);
    if (given.is_absolute()) {
        return existsFile(given) ? given.string() : std::string{};
    }

    std::vector<std::filesystem::path> candidates;
    candidates.push_back(given);
    candidates.push_back(std::filesystem::path("..") / given);

    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !exe.empty()) {
        const std::filesystem::path exeDir = exe.parent_path();
        candidates.push_back(exeDir / given);
        candidates.push_back(exeDir.parent_path() / given);
    }

    for (const auto& candidate : candidates) {
        if (existsFile(candidate)) {
            return std::filesystem::absolute(candidate, ec).lexically_normal().string();
        }
    }
    return {};
}

bool loadGifAnimation(const std::string& path, int targetWidth, int targetHeight, GifAnimation& out, std::string& error)
{
    out = GifAnimation{};
    if (targetWidth <= 0 || targetHeight <= 0) {
        error = "invalid target size";
        return false;
    }

    const std::string resolved = resolveAssetPath(path);
    if (resolved.empty()) {
        error = "file not found: " + path;
        return false;
    }

    try {
        std::call_once(g_magickInit, []() { Magick::InitializeMagick(nullptr); });

        std::vector<Magick::Image> raw;
        Magick::readImages(&raw, resolved);
        if (raw.empty()) {
            error = "no frames in " + resolved;
            return false;
        }

        std::vector<Magick::Image> frames;
        Magick::coalesceImages(&frames, raw.begin(), raw.end());
        if (frames.empty()) {
            error = "coalesce produced no frames for " + resolved;
            return false;
        }

        const int srcW = static_cast<int>(frames.front().columns());
        const int srcH = static_cast<int>(frames.front().rows());
        if (srcW <= 0 || srcH <= 0) {
            error = "invalid GIF dimensions in " + resolved;
            return false;
        }

        // Fit into the canvas while preserving the aspect ratio, centered.
        const double scale = std::min(static_cast<double>(targetWidth) / srcW, static_cast<double>(targetHeight) / srcH);
        const int dstW = std::max(1, std::min(targetWidth, static_cast<int>(srcW * scale + 0.5)));
        const int dstH = std::max(1, std::min(targetHeight, static_cast<int>(srcH * scale + 0.5)));
        const int offX = (targetWidth - dstW) / 2;
        const int offY = (targetHeight - dstH) / 2;
        const int interpolation = (scale < 1.0) ? cv::INTER_AREA : cv::INTER_NEAREST;

        out.width = targetWidth;
        out.height = targetHeight;
        out.sourceWidth = srcW;
        out.sourceHeight = srcH;
        out.sourceFrames = frames.size();
        out.path = resolved;

        for (auto& image : frames) {
            image.modifyImage();
            cv::Mat rgba(srcH, srcW, CV_8UC4);
            // RGBA so transparent pixels of the composited frame can be drawn as background.
            image.write(0, 0, srcW, srcH, "RGBA", Magick::CharPixel, rgba.data);

            cv::Mat scaled;
            if (dstW != srcW || dstH != srcH) {
                cv::resize(rgba, scaled, cv::Size(dstW, dstH), 0, 0, interpolation);
            } else {
                scaled = rgba;
            }

            GifFrame frame;
            frame.rgb.assign(static_cast<std::size_t>(targetWidth) * targetHeight * 3, 0);
            for (int y = 0; y < dstH; ++y) {
                for (int x = 0; x < dstW; ++x) {
                    const cv::Vec4b px = scaled.at<cv::Vec4b>(y, x);
                    const unsigned alpha = px[3];
                    const std::size_t idx = (static_cast<std::size_t>(y + offY) * targetWidth + (x + offX)) * 3;
                    frame.rgb[idx + 0] = static_cast<uint8_t>(px[0] * alpha / 255);
                    frame.rgb[idx + 1] = static_cast<uint8_t>(px[1] * alpha / 255);
                    frame.rgb[idx + 2] = static_cast<uint8_t>(px[2] * alpha / 255);
                }
            }

            // GraphicsMagick delay is in 1/100 s. Browsers treat 0/1 as ~100 ms; clamp to >= 30 ms for the panel.
            int delayMs = static_cast<int>(image.animationDelay()) * 10;
            if (delayMs < 20) {
                delayMs = 100;
            } else if (delayMs < 30) {
                delayMs = 30;
            }
            frame.delayMs = delayMs;
            out.totalDurationMs += delayMs;
            out.frames.push_back(std::move(frame));
        }
    } catch (const Magick::Exception& e) {
        error = std::string("GraphicsMagick: ") + e.what();
        out = GifAnimation{};
        return false;
    } catch (const cv::Exception& e) {
        error = std::string("OpenCV: ") + e.what();
        out = GifAnimation{};
        return false;
    } catch (const std::exception& e) {
        error = e.what();
        out = GifAnimation{};
        return false;
    }

    return !out.frames.empty();
}
