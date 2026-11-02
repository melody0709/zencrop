#pragma once

// 运行时语言状态的窄接口。
//
// 只有需要 `S::IsChinese()` 做文案分支的 TU 才包含本头；完整文案表仍在
// `core/Strings.h`。这样可避免为一行三元表达式把 `Strings.h` 这个枢纽头
// 扩散到更多直接包含者（架构守卫的 hubHeaderDirectIncluders 指标）。
namespace S {

// 从持久化设置读取语言；`Auto` 时按系统 UI 语言决定。启动时调用一次。
void InitLanguage();

void SetLanguage(bool chinese);

bool IsChinese();

// 系统 UI 语言是否为中文。用于预览“自动”选项，而不从当前预览状态推导。
bool IsSystemChinese();

}  // namespace S
