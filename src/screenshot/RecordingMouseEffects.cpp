#include "screenshot/RecordingMouseEffects.h"

#include <algorithm>
#include <cmath>

namespace {

bool Contains(std::span<const RECT> rects, POINT point) {
    return std::ranges::any_of(rects, [point](const RECT& rect) { return PtInRect(&rect, point); });
}

DWORD Tint(DWORD color, unsigned alpha) {
    const auto premultiply = [=](int shift) { return ((((color >> shift) & 255u) * alpha + 127) / 255) << shift; };
    return (static_cast<DWORD>(alpha) << 24) | premultiply(16) | premultiply(8) | premultiply(0);
}

void DrawDisc(std::span<DWORD> pixels, UINT width, UINT height, POINT p, int radius, int inner, DWORD color,
    unsigned alpha, bool behind) {
    const int outer2 = radius * radius;
    const int inner2 = inner * inner;
    const DWORD tint = Tint(color, alpha);
    for (int y = (std::max)(0L, p.y - radius); y <= (std::min)(static_cast<LONG>(height) - 1, p.y + radius); ++y) {
        for (int x = (std::max)(0L, p.x - radius); x <= (std::min)(static_cast<LONG>(width) - 1, p.x + radius); ++x) {
            const int dx = x - p.x;
            const int dy = y - p.y;
            const int distance2 = dx * dx + dy * dy;
            if (distance2 < inner2 || distance2 > outer2) continue;
            DWORD& pixel = pixels[static_cast<size_t>(y) * width + x];
            pixel = behind ? RecordingMouseEffectLayer::Blend(tint, pixel) : RecordingMouseEffectLayer::Blend(pixel, tint);
        }
    }
}

struct TrailVertex {
    float x, y, radius;
};

void DrawTrailSegment(RecordingMouseEffectLayer& layer, TrailVertex from, TrailVertex to, DWORD color) {
    if (from.radius <= 0 && to.radius <= 0) return;
    const bool vertical = std::abs(to.y - from.y) > std::abs(to.x - from.x);
    if (vertical) {
        std::swap(from.x, from.y);
        std::swap(to.x, to.y);
    }
    if (from.x > to.x) std::swap(from, to);
    const float dx = to.x - from.x, dy = to.y - from.y;
    const float lengthSquared = dx * dx + dy * dy;
    const float limit = (std::max)(from.radius, to.radius) + 0.5f;
    const int majorMin = vertical ? layer.bounds.top : layer.bounds.left;
    const int majorMax = vertical ? layer.bounds.bottom : layer.bounds.right;
    const int minorMin = vertical ? layer.bounds.left : layer.bounds.top;
    const int minorMax = vertical ? layer.bounds.right : layer.bounds.bottom;
    const size_t stride = layer.bounds.right - layer.bounds.left;
    // Walk the major axis so even a long diagonal only visits pixels near the stroke.
    for (int major = (std::max)(majorMin, static_cast<int>(std::floor(from.x - limit)));
         major < (std::min)(majorMax, static_cast<int>(std::ceil(to.x + limit)) + 1); ++major) {
        const float cx = static_cast<float>(major);
        const float center = dx > 0 ? from.y + dy * std::clamp((cx - from.x) / dx, 0.0f, 1.0f) : from.y;
        const float reach = limit * 1.415f;
        for (int minor = (std::max)(minorMin, static_cast<int>(std::floor(center - reach)));
             minor < (std::min)(minorMax, static_cast<int>(std::ceil(center + reach)) + 1); ++minor) {
            const float px = cx - from.x, py = static_cast<float>(minor) - from.y;
            const float t = lengthSquared > 0 ? std::clamp((px * dx + py * dy) / lengthSquared, 0.0f, 1.0f) : 0;
            const float radius = std::lerp(from.radius, to.radius, t);
            const float ox = px - t * dx, oy = py - t * dy;
            const float distance = std::sqrt(ox * ox + oy * oy);
            const float coverage = std::clamp(radius + 0.5f - distance, 0.0f, (std::min)(1.0f, radius * 2));
            const auto alpha = static_cast<unsigned>(coverage * 255 + 0.5f);
            const int x = vertical ? minor : major;
            const int y = vertical ? major : minor;
            auto& target = layer.pixels[static_cast<size_t>(y - layer.bounds.top) * stride + x - layer.bounds.left];
            if (alpha > (target >> 24)) target = Tint(color, alpha);
        }
    }
}

} // namespace

void RecordingMouseEffects::SetToolbarRects(std::span<const RECT> toolbar) {
    std::lock_guard lock(mutex_);
    toolbar_.assign(toolbar.begin(), toolbar.end());
}

void RecordingMouseEffects::AddClick(POINT screen, DWORD messageTime, bool recording) {
    std::lock_guard lock(mutex_);
    if (discardClicksThrough_ && static_cast<LONG>(messageTime - *discardClicksThrough_) <= 0) return;
    if (Contains(toolbar_, screen)) return;
    if (clickCount_ == queuedClicks_.size()) {
        std::move(queuedClicks_.begin() + 1, queuedClicks_.end(), queuedClicks_.begin());
        --clickCount_;
    }
    queuedClicks_[clickCount_++] = {screen, messageTime, true, recording};
}

void RecordingMouseEffects::DropConsumedClicks() {
    const auto keep = std::remove_if(queuedClicks_.begin(), queuedClicks_.begin() + clickCount_, [](const Click& click) {
        return !click.previewPending && !click.recordingPending;
    });
    clickCount_ = static_cast<size_t>(keep - queuedClicks_.begin());
}

void RecordingMouseEffects::Clear() {
    std::lock_guard lock(mutex_);
    clickCount_ = 0;
    discardClicksThrough_ = GetTickCount();
    sampled_.cursor.reset();
    sampled_.trailCount = sampled_.rippleCount = 0;
    sampled_.visible = false;
}

void RecordingMouseEffects::Snapshot::ExpireTrail() {
    size_t first = 0;
    while (first < trailCount && now - trailMarks[first].tick >= trailLifetime) ++first;
    // Keep one predecessor for a smooth taper where the surviving segment starts.
    if (first > 0 && first < trailCount && trailMarks[first].connected) --first;
    if (first) std::move(trailMarks.begin() + first, trailMarks.begin() + trailCount, trailMarks.begin());
    trailCount -= first;
}

bool RecordingMouseEffects::Sample(const RECT& selection, int64_t activeTime, std::optional<POINT> screen) {
    std::lock_guard lock(mutex_);
    auto& state = sampled_;
    state.source = {selection.right - selection.left, selection.bottom - selection.top};
    state.trail = trailColor.load();
    state.ripple = clickColor.load();
    state.spotlight = highlight.load();
    state.trailLifetime = std::clamp(trailDurationMs.load(), 100u, 2000u) * 10'000;
    state.rippleLifetime = std::clamp(rippleDurationMs.load(), 100u, 2000u) * 10'000;
    state.now = activeTime;

    const auto insert = [](auto& marks, size_t& count, Mark mark) {
        if (count == marks.size()) {
            std::move(marks.begin() + 1, marks.end(), marks.begin());
            --count;
        }
        marks[count++] = mark;
    };
    const auto relative = [&](POINT p) { return POINT{p.x - selection.left, p.y - selection.top}; };
    if (screen && (!PtInRect(&selection, *screen) || Contains(toolbar_, *screen))) screen.reset();
    const auto previous = state.cursor;
    state.cursor = screen ? std::optional{relative(*screen)} : std::nullopt;
    for (auto& click : std::span(queuedClicks_).first(clickCount_)) {
        if (click.previewPending && state.ripple && PtInRect(&selection, click.screen)) {
            insert(state.ripples, state.rippleCount, {relative(click.screen), activeTime});
        }
        click.previewPending = false;
    }
    DropConsumedClicks();
    state.rippleCount = state.ripple ? static_cast<size_t>(std::remove_if(state.ripples.begin(),
        state.ripples.begin() + state.rippleCount, [&](const Mark& mark) {
            return activeTime - mark.tick >= state.rippleLifetime;
        }) - state.ripples.begin()) : 0;

    auto& marks = state.trailMarks;
    auto& count = state.trailCount;
    state.ExpireTrail();
    if (!state.trail) count = 0;
    if (state.trail && state.cursor &&
        (!count || !previous || previous->x != state.cursor->x || previous->y != state.cursor->y)) {
        insert(marks, count, {*state.cursor, activeTime, previous.has_value() && count != 0});
    }
    state.visible = (state.spotlight && state.cursor.has_value()) || state.rippleCount != 0 ||
        (count > 1 && std::any_of(marks.begin() + 1, marks.begin() + count, [](const Mark& mark) { return mark.connected; }));
    return state.visible;
}

void RecordingMouseEffects::RenderPreview(RecordingMouseEffectLayer& layer, UINT width, UINT height, float trailScale) const {
    const auto snapshot = [&]() -> std::optional<Snapshot> {
        std::lock_guard lock(mutex_);
        if (!sampled_.visible) return std::nullopt;
        return sampled_;
    }();
    Draw(snapshot ? &*snapshot : nullptr, layer, width, height, trailScale);
}

void RecordingMouseEffects::RenderRecording(RecordingMouseEffectLayer& layer, UINT width, UINT height,
    const RECT& selection, ULONGLONG nowMs) {
    const auto snapshot = [&]() -> std::optional<Snapshot> {
        std::lock_guard lock(mutex_);
        if (!sampled_.visible && !clickCount_) return std::nullopt;
        auto state = sampled_;
        state.now = static_cast<int64_t>(nowMs) * 10'000;
        state.ExpireTrail();
        state.source = {selection.right - selection.left, selection.bottom - selection.top};
        state.ripple = clickColor.load();
        const auto lifetimeMs = std::clamp(rippleDurationMs.load(), 100u, 2000u);
        state.rippleLifetime = static_cast<int64_t>(lifetimeMs) * 10'000;
        state.rippleCount = 0;
        for (auto& click : std::span(queuedClicks_).first(clickCount_)) {
            if (!click.recordingPending) continue;
            const auto elapsed = static_cast<LONG>(static_cast<DWORD>(nowMs) - click.tick);
            if (elapsed < 0) continue;
            const auto age = static_cast<unsigned>(elapsed);
            // A missed short ripple can appear on one late frame, within one 5 fps frame interval.
            if (!state.ripple || !PtInRect(&selection, click.screen) ||
                (age >= lifetimeMs && (click.seenByRecorder || age >= lifetimeMs + 200))) {
                click.recordingPending = false;
                continue;
            }
            const auto visibleAge = click.seenByRecorder ? age : (std::min)(age, lifetimeMs * 3 / 4);
            click.seenByRecorder = true;
            state.ripples[state.rippleCount++] = {
                {click.screen.x - selection.left, click.screen.y - selection.top},
                state.now - static_cast<int64_t>(visibleAge) * 10'000};
        }
        DropConsumedClicks();
        return state;
    }();
    Draw(snapshot ? &*snapshot : nullptr, layer, width, height, 1.0f);
}

void RecordingMouseEffects::Draw(const Snapshot* snapshot, RecordingMouseEffectLayer& layer, UINT width, UINT height,
    float trailScale) {
    layer.pixels.clear();
    layer.bounds = {};
    if (!snapshot || width == 0 || height == 0) return;
    const auto& state = *snapshot;
    if (state.source.cx <= 0 || state.source.cy <= 0) return;
    const float scaleX = static_cast<float>(width) / state.source.cx;
    const float scaleY = static_cast<float>(height) / state.source.cy;
    const float discScale = (std::min)(scaleX, scaleY);
    const float trailRadius = 2.5f * trailScale;
    const auto scale = [&](POINT point) {
        return POINT{std::lround(point.x * scaleX), std::lround(point.y * scaleY)};
    };
    const RECT frame{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    const auto include = [&](POINT point, int radius) {
        const RECT extent{point.x - radius, point.y - radius, point.x + radius + 1, point.y + radius + 1};
        UnionRect(&layer.bounds, &layer.bounds, &extent);
    };
    if (state.spotlight && state.cursor) include(scale(*state.cursor), std::lround(15 * discScale));
    const int trailMargin = static_cast<int>(std::ceil(trailRadius + 1));
    for (size_t index = 1; index < state.trailCount; ++index) {
        if (!state.trailMarks[index].connected) continue;
        include(scale(state.trailMarks[index - 1].point), trailMargin);
        include(scale(state.trailMarks[index].point), trailMargin);
    }
    for (size_t index = 0; index < state.rippleCount; ++index) {
        include(scale(state.ripples[index].point), std::lround(27 * discScale));
    }
    if (!IntersectRect(&layer.bounds, &layer.bounds, &frame)) return;
    const auto columns = static_cast<UINT>(layer.bounds.right - layer.bounds.left);
    const auto rows = static_cast<UINT>(layer.bounds.bottom - layer.bounds.top);
    layer.pixels.resize(static_cast<size_t>(columns) * rows);
    const auto draw = [&](POINT point, int radius, int inner, DWORD color, unsigned alpha, bool behind) {
        point = scale(point);
        point.x -= layer.bounds.left;
        point.y -= layer.bounds.top;
        const auto outer = (std::max)(1L, std::lround(radius * discScale));
        DrawDisc(layer.pixels, columns, rows, point, outer, (std::min)(outer - 1, std::lround(inner * discScale)),
            color, alpha, behind);
    };
    const auto vertex = [&](const Mark& mark) {
        const float age = std::clamp(static_cast<float>(state.now - mark.tick) / state.trailLifetime, 0.0f, 1.0f);
        return TrailVertex{mark.point.x * scaleX, mark.point.y * scaleY, trailRadius * (1 - age * age)};
    };
    for (size_t index = 1; index < state.trailCount; ++index) {
        if (!state.trailMarks[index].connected) continue;
        DrawTrailSegment(layer, vertex(state.trailMarks[index - 1]), vertex(state.trailMarks[index]), state.trail);
    }
    if (state.spotlight && state.cursor) draw(*state.cursor, 15, 12, 0x00ffcf38u, 210, true);
    for (size_t index = 0; index < state.rippleCount; ++index) {
        const auto age = state.now - state.ripples[index].tick;
        const int radius = 7 + static_cast<int>(20 * age / state.rippleLifetime);
        const unsigned alpha = static_cast<unsigned>(238 * (state.rippleLifetime - age) / state.rippleLifetime);
        draw(state.ripples[index].point, radius, radius - 3, state.ripple, alpha, false);
    }
}
