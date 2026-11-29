#pragma once

#include "ocr/OcrTextGeometry.h"
#include "ocr/OcrUtils.h"

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

struct InPlaceOcrDisplayTransform {
    int imageWidth = 0;
    int imageHeight = 0;
    int drawLeft = 0;
    int drawTop = 0;
    int drawWidth = 0;
    int drawHeight = 0;
    int rotationQuarterTurns = 0; // 0, 1 (90 CW), 2 (180), 3 (270 CW)
    bool flipH = false;
    bool flipV = false;
};

POINT InPlaceOcrClientToImagePoint(POINT localPt, const InPlaceOcrDisplayTransform& tx);
RECT InPlaceOcrImageToClientRect(const RECT& imgRect, const InPlaceOcrDisplayTransform& tx);

class InPlaceOcrOverlay {
public:
    InPlaceOcrOverlay() = default;
    ~InPlaceOcrOverlay();

    uint64_t BeginRequest() {
        m_requestPending = true;
        return ++m_requestId;
    }
    bool AcceptResult(uint64_t requestId);
    bool IsPending() const { return m_requestPending; }

    InPlaceOcrOverlay(const InPlaceOcrOverlay&) = delete;
    InPlaceOcrOverlay& operator=(const InPlaceOcrOverlay&) = delete;

    void SetCallbacks(
        std::function<void()> onInvalidate,
        std::function<void(const std::wstring&)> onCopiedToast,
        std::function<void(const std::wstring&, const RECT&)> onTranslateText,
        std::function<void()> onClosed);

    void Activate(HWND ownerWindow, const RECT& anchorScreenRect, OcrOutput output);
    void Deactivate(bool notifyClosed = false);
    bool IsActive() const { return m_active; }
    bool IsDragging() const { return m_active && m_model.IsDragging(); }

    void UpdateAnchorRect(const RECT& anchorScreenRect);
    void SetPreserveLineBreaks(bool preserve);
    bool PreserveLineBreaks() const { return m_preserveLineBreaks; }

    bool OnLButtonDown(POINT localPt, const InPlaceOcrDisplayTransform& tx, bool extendSelection);
    bool OnMouseMove(POINT localPt, const InPlaceOcrDisplayTransform& tx);
    bool OnLButtonUp(POINT localPt, const InPlaceOcrDisplayTransform& tx);
    bool OnKeyDown(unsigned int vk, bool ctrl, bool shift, bool alt);

    bool IsPointOverText(POINT localPt, const InPlaceOcrDisplayTransform& tx) const;
    bool HasSelection() const { return m_active && m_model.HasSelection(); }
    std::wstring SelectedOrAllText() const;

    void PaintOnBuffer(
        DWORD* pixels,
        int bitmapWidth,
        int bitmapHeight,
        const InPlaceOcrDisplayTransform& tx) const;

    void RepositionActionBar();

private:
    enum class BarCommand {
        Copy = 1,
        SelectAll = 2,
        ToggleLineBreaks = 3,
        Translate = 4,
        Close = 5,
    };

    struct BarButtonRect {
        BarCommand cmd = BarCommand::Copy;
        RECT rect = {};
        std::wstring label;
    };

    uint64_t m_requestId = 0;
    bool m_requestPending = false;
    bool m_active = false;
    bool m_preserveLineBreaks = true;
    HWND m_ownerWindow = nullptr;
    RECT m_anchorScreenRect = {};
    OcrTextSelectionModel m_model;

    DWORD m_lastClickTick = 0;
    POINT m_lastClickLocalPt = {};
    int m_clickStreak = 0;

    HWND m_barHwnd = nullptr;
    int m_barWidth = 0;
    int m_barHeight = 0;
    int m_barHoverIndex = -1;
    std::vector<BarButtonRect> m_barButtons;

    std::function<void()> m_onInvalidate;
    std::function<void(const std::wstring&)> m_onCopiedToast;
    std::function<void(const std::wstring&, const RECT&)> m_onTranslateText;
    std::function<void()> m_onClosed;

    void CreateActionBar();
    void DestroyActionBar();
    void RebuildActionBarButtons();
    void ExecuteBarCommand(BarCommand cmd);
    void CopySelectionToClipboard();
    void PaintActionBar(HWND hwnd);
    static LRESULT CALLBACK BarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT BarMessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
};
