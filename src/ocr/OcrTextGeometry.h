#pragma once

#include <windows.h>

#include <string>
#include <vector>

struct OcrWordBox {
    std::wstring text;
    RECT bounds = {};
};

struct OcrTextLineBox {
    std::wstring text;
    RECT bounds = {};
    std::vector<OcrWordBox> words;
    bool exactWordBounds = false;
};

void EnsureLineWordBoxes(OcrTextLineBox& line);

class OcrTextSelectionModel {
public:
    struct TextPos {
        int line = -1;
        int charIndex = 0;

        bool operator==(const TextPos&) const = default;
    };

    void Reset();
    void SetLines(
        std::vector<OcrTextLineBox> lines,
        int imageWidth,
        int imageHeight,
        const std::wstring& fallbackFullText = L"");

    bool IsEmpty() const { return m_lines.empty(); }
    int ImageWidth() const { return m_imageWidth; }
    int ImageHeight() const { return m_imageHeight; }
    const std::vector<OcrTextLineBox>& Lines() const { return m_lines; }

    void BeginDrag(int imgX, int imgY, bool extendSelection = false);
    void UpdateDrag(int imgX, int imgY);
    void EndDrag();
    bool IsDragging() const { return m_dragging; }

    void DoubleClickAt(int imgX, int imgY);
    void TripleClickAt(int imgX, int imgY);
    void SelectLine(int lineIndex);
    void SelectAll();
    void ClearSelection();

    bool HasSelection() const;
    bool IsPointOverText(int imgX, int imgY) const;
    std::wstring GetSelectedText(bool preserveLineBreaks) const;
    std::wstring GetAllText(bool preserveLineBreaks) const;
    std::vector<RECT> GetSelectionHighlightRects() const;
    RECT GetSelectionBoundingRect() const;

private:
    std::vector<OcrTextLineBox> m_lines;
    std::vector<std::vector<RECT>> m_charRects;
    int m_imageWidth = 0;
    int m_imageHeight = 0;
    TextPos m_anchor;
    TextPos m_active;
    bool m_dragging = false;

    void RebuildCharRects();
    TextPos HitTestPosition(int imgX, int imgY) const;
    int FindLineIndexAt(int imgX, int imgY) const;
    void GetOrderedRange(TextPos& outStart, TextPos& outEnd) const;
    static std::wstring JoinLinesSmart(const std::vector<std::wstring>& parts, bool preserveLineBreaks);
};
