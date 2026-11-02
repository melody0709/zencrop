#include "ocr/ui/DashboardModels.h"

#include <iostream>
#include <string>

static int g_fail = 0;
static void Expect(bool c, const char* n) {
    if (!c) { std::cerr << "FAIL " << n << "\n"; ++g_fail; }
    else std::cout << "PASS " << n << "\n";
}

int main() {
    Expect(DashboardItemStatusFromBatch(BatchOcrTaskStatus::Pending) == DashboardItemStatus::Pending, "pending");
    Expect(DashboardItemStatusFromBatch(BatchOcrTaskStatus::Recognizing) == DashboardItemStatus::Recognizing, "rec");
    Expect(DashboardItemStatusFromBatch(BatchOcrTaskStatus::Writing) == DashboardItemStatus::Writing, "write");
    Expect(DashboardItemStatusFromBatch(BatchOcrTaskStatus::Completed) == DashboardItemStatus::Completed, "done");
    Expect(DashboardItemStatusFromBatch(BatchOcrTaskStatus::Failed) == DashboardItemStatus::Failed, "fail");
    Expect(DashboardItemStatusFromBatch(BatchOcrTaskStatus::Canceled) == DashboardItemStatus::Canceled, "cancel");

    Expect(DashboardProjectionFileName(L"C:\\a\\b\\c.png") == L"c.png", "file name");
    Expect(DashboardProjectionFileName(L"only.txt") == L"only.txt", "bare name");
    Expect(DashboardProjectionNormalizePath(L"C:/Tmp/A/") == L"c:\\tmp\\a", "normalize");
    Expect(DashboardProjectionTextEquals(L"AbC", L"abc"), "text eq");
    Expect(!DashboardProjectionTextEquals(L"", L"x"), "empty not eq");

    // I18N: 全局活动摘要的中文分支（此前只有英文默认值被测到）。
    DashboardRuntimeSnapshot canceling;
    canceling.canceling = true;
    const GlobalActivitySegments zhActivity = BuildGlobalActivitySegments(canceling, 0, true);
    const GlobalActivitySegments enActivity = BuildGlobalActivitySegments(canceling, 0, false);
    Expect(zhActivity.hasLive, "activity zh live");
    Expect(zhActivity.wideText.find(L"正在取消") != std::wstring::npos, "activity zh canceling");
    Expect(enActivity.wideText.find(L"Canceling") != std::wstring::npos, "activity en canceling");
    Expect(zhActivity.wideText != enActivity.wideText, "activity zh differs from en");

    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
