#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// 表情图片的导入处理：用 WIC 解码、识别动图，再另存成 PNG。导入不改用户的图——裁边只用在
// 自动打标签发给模型的那份副本上。裁边算法（ComputeCropBox）只吃像素、不碰文件，测试用合成像素直接验。
namespace stickers::image
{
// 只认这几种：png / jpg / jpeg / gif / webp。
bool IsSupportedFile(const std::filesystem::path &path);

// 首帧尺寸与是否多帧（GIF 动图）。解不出来返回 false。
bool Measure(const std::filesystem::path &path, int *width, int *height, bool *animated);

struct Saved
{
    std::string file; // 落在包目录里的文件名，已转 UTF-8
    int width = 0;    // 存盘图的尺寸，与源图一致（动图是首帧尺寸）
    int height = 0;
    bool animated = false;
};

// 把 source 读进来、原样（不裁边）以 <base_name>.png 存进 destination_dir；动图整份复制，
// 文件名沿用原扩展名（GIF 的动画只能靠原字节保住）。
bool SaveImport(const std::filesystem::path &source, const std::filesystem::path &destination_dir,
                const std::string &base_name, Saved *saved, std::string *error);

// 去重用的文件摘要（小写十六进制）；读不了返回空串。
std::string Sha256File(const std::filesystem::path &path);

// 裁边框，原图像素坐标，宽高至少为 1。
struct CropBox
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// BGRA（预乘 alpha）像素上找主体：取边缘像素的主色当背景，与背景差异大的格子标记出来，
// 降采样后取面积最大的连通区域的外接框。判断不出明显主体（占满整图、区域太小、一片空白）
// 时返回整图。只给自动打标签用，裁的是发给模型的那份副本；导入存盘不经过它。
// 纯函数，改算法先看 test_sticker_library 里的合成用例。
CropBox ComputeCropBox(const std::vector<std::uint8_t> &bgra, int width, int height);
} // namespace stickers::image
