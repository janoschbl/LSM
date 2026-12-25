#pragma once

#include "streamer.hpp"

#include <algorithm>
#include <cstdlib>

namespace lsm::lnx {

inline bool contains_window(const GuestWindow& parent, const GuestWindow& child) {
    return child.x >= parent.x && child.y >= parent.y &&
           child.x + child.w <= parent.x + parent.w &&
           child.y + child.h <= parent.y + parent.h;
}

inline bool show_inline(const GuestWindow& child, const GuestWindow& parent, bool inline_modals,
                        const GuestWindow* root = nullptr) {
    if (!child.independent || child.parent != parent.wid || child.pid != parent.pid) return false;
    if (child.kind == WindowKind::Overlay) return true;
    if (inline_modals && child.kind == WindowKind::Dialog && child.modal) return true;
    if (child.kind == WindowKind::Menu) {
        const GuestWindow& box = root ? *root : parent;
        return contains_window(box, child);
    }
    return false;
}

struct InlineRect {
    double x, y, w, h;

    bool to_local(const GuestWindow& window, double& px, double& py) const {
        if (w <= 0 || h <= 0 || px < x || py < y || px >= x + w || py >= y + h) return false;
        px = (px - x) * window.w / w;
        py = (py - y) * window.h / h;
        return true;
    }
};

inline InlineRect inline_bounds(const GuestWindow& root, const GuestWindow& parent,
                                InlineRect anchor, const GuestWindow& child) {
    const double sx = anchor.w / parent.w, sy = anchor.h / parent.h;
    const double fit = std::min({1.0, root.w / (child.w * sx), root.h / (child.h * sy)});
    const double w = child.w * sx * fit, h = child.h * sy * fit;
    return {std::clamp(anchor.x + (child.x - parent.x) * sx, 0.0, std::max(0.0, root.w - w)),
            std::clamp(anchor.y + (child.y - parent.y) * sy, 0.0, std::max(0.0, root.h - h)), w, h};
}

inline bool safari_address_popup(const GuestWindow& child, const GuestWindow& parent) {
    // Safari exposes autocomplete as a layer-zero window. Without Accessibility access,
    // recognize only the panel centered under the address bar and inside its browser window.
    const int top = child.y - parent.y;
    return child.bundle == "com.apple.Safari" && child.layer == 0 &&
           top >= 34 && top <= 96 && child.w < parent.w && child.h * 2 < parent.h &&
           std::abs(2 * (child.x - parent.x) + child.w - parent.w) <= 48 &&
           contains_window(parent, child);
}

inline bool chromium_status_strip(const GuestWindow& child, const GuestWindow& parent) {
    // Chromium/Electron link-hover URL preview strips (e.g. 631x25) are untitled layer-0
    // windows fully inside their parent browser window.
    return child.layer == 0 && child.h <= 48 && child.title.empty() && parent.h > 120 &&
           contains_window(parent, child);
}

inline void attach_popup(GuestWindow& child, const GuestWindow& parent) {
    if (child.system_overlay || !parent.normal() || child.pid != parent.pid || child.z <= parent.z)
        return;
    if (child.layer == 0 && !safari_address_popup(child, parent) && !chromium_status_strip(child, parent)) return;
    child.parent = parent.wid;
    child.embedded = contains_window(parent, child);
}

inline bool covers_window(const GuestWindow& front, const GuestWindow& back) {
    return front.z > back.z && !(front.embedded && front.parent == back.wid);
}

inline bool blocks_click(const GuestWindow& overlay, const GuestWindow& window, int x, int y) {
    return overlay.system_overlay && covers_window(overlay, window) &&
           x >= overlay.x && x < overlay.x + overlay.w && y >= overlay.y && y < overlay.y + overlay.h;
}

} // namespace lsm::lnx
