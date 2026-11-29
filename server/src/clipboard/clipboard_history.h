#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ClipboardHistory
{
constexpr size_t kMaxItems = 50;
constexpr size_t kMaxChars = 4000;

std::filesystem::path StorePath();
std::vector<std::wstring> Load();
bool AddText(std::wstring text);
bool RemoveText(const std::wstring &text);
void Clear();
bool IsEnabled();
bool SetEnabled(bool enabled);
std::filesystem::file_time_type StoreWriteTime();
std::filesystem::file_time_type ConfigWriteTime();
// 我们自己刚写入剪贴板的那一次不要记进历史（表情上屏的图片写入）。传入写入完成后的剪贴板序号，
// 监听线程遇到同一个序号就跳过，下一次别人的复制照旧记录。
void IgnoreSequence(std::uint32_t sequence);
} // namespace ClipboardHistory

namespace ClipboardMonitor
{
void Start();
void Stop();
void Sync(bool enabled);
bool IsRunning();
} // namespace ClipboardMonitor
