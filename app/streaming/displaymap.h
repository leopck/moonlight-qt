#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Pure display mapping and cursor conversion helpers. No Qt or SDL types.
namespace productivity {

struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool valid() const
    {
        return width > 0 && height > 0;
    }

    bool contains(int px, int py) const
    {
        return px >= x && px < x + width && py >= y && py < y + height;
    }
};

struct HostDisplay {
    std::string id;      // Exact host selector from /displaylist <Name>.
    std::string name;    // Friendly display name, or id when absent.
    Rect bounds;         // Desktop coordinates; may be invalid when not reported.
    int rotation = 0;
    int refreshX100 = 0;
    bool hdr = false;
    bool primary = false;
    bool active = false;
    bool hasGeometry = true;
};

struct LocalDisplay {
    int index = 0;       // Platform display index (SDL display index).
    Rect bounds;
    bool primary = false;
};

struct DisplayMapping {
    std::vector<int> hostToLocal; // Index into locals, or -1 for a movable window.
};

struct CursorPosition {
    int x = 0;
    int y = 0;
    int referenceWidth = 0;
    int referenceHeight = 0;
    bool valid = false;
};

// Assignment returned by a pinned /launch or /resume in ProductivityDisplay.
struct HostDisplayAssignment {
    bool present = false;
    std::string id;
    Rect bounds;   // X/Y/Width/Height of this display.
    Rect desktop;  // DesktopX/Y/Width/Height of the virtual desktop.
    int64_t totalPixels = 0; // Sum of Width*Height over all attached displays.
};

constexpr int k_BusyRetryCount = 20;
constexpr int k_BusyRetryDelayMs = 500;
constexpr int k_ReconnectStaggerMs = 700;

// Returns the delay before the next busy retry, or -1 when the retries are
// exhausted. Attempt 0 is the first retry after the initial request.
inline int busyRetryDelayMs(int attempt)
{
    return attempt >= 0 && attempt < k_BusyRetryCount ? k_BusyRetryDelayMs : -1;
}

// Staggers secondary children after a network drop by their monitor index.
inline int reconnectStaggerMs(int monitorIndex)
{
    return monitorIndex > 0 ? monitorIndex * k_ReconnectStaggerMs : 0;
}

// Per-stream share: totalBitrateKbps * displayPixels / totalPixels, with a
// floor. A missing TotalPixels (<= 0) keeps the full configured bitrate.
inline int displayBitrateKbps(int totalBitrateKbps,
                              int64_t displayPixels,
                              int64_t totalPixels,
                              int floorKbps = 2000)
{
    if (totalBitrateKbps <= 0) {
        return 0;
    }
    if (totalPixels <= 0) {
        return totalBitrateKbps;
    }
    if (floorKbps < 0) {
        floorKbps = 0;
    }
    if (displayPixels <= 0) {
        return floorKbps;
    }
    const int64_t share =
        static_cast<int64_t>(totalBitrateKbps) * displayPixels / totalPixels;
    return static_cast<int>(std::max<int64_t>(share, floorKbps));
}

// Split the configured bitrate across displays using the same per-stream
// formula as the primary, so primary and map-derived splits agree.
inline std::vector<int> splitBitrateByPixels(const std::vector<int64_t>& pixelCounts,
                                             int totalBitrateKbps,
                                             int floorKbps = 2000)
{
    int64_t totalPixels = 0;
    for (int64_t pixels : pixelCounts) {
        if (pixels > 0) {
            totalPixels += pixels;
        }
    }
    std::vector<int> result;
    result.reserve(pixelCounts.size());
    for (int64_t pixels : pixelCounts) {
        result.push_back(displayBitrateKbps(totalBitrateKbps, pixels,
                                            totalPixels, floorKbps));
    }
    return result;
}

inline Rect hostDesktopBounds(const std::vector<HostDisplay>& hosts)
{
    Rect result;
    bool have = false;
    for (const HostDisplay& host : hosts) {
        if (!host.hasGeometry || !host.bounds.valid()) {
            continue;
        }
        if (!have) {
            result = host.bounds;
            have = true;
        } else {
            const int left = (std::min)(result.x, host.bounds.x);
            const int top = (std::min)(result.y, host.bounds.y);
            const int right = (std::max)(result.x + result.width,
                                       host.bounds.x + host.bounds.width);
            const int bottom = (std::max)(result.y + result.height,
                                        host.bounds.y + host.bounds.height);
            result.x = left;
            result.y = top;
            result.width = right - left;
            result.height = bottom - top;
        }
    }
    return result;
}

inline int primaryHostIndex(const std::vector<HostDisplay>& hosts)
{
    if (hosts.empty()) {
        return -1;
    }
    for (std::size_t i = 0; i < hosts.size(); ++i) {
        if (hosts[i].primary) {
            return static_cast<int>(i);
        }
    }
    for (std::size_t i = 0; i < hosts.size(); ++i) {
        if (hosts[i].hasGeometry && hosts[i].bounds.valid() &&
            hosts[i].bounds.contains(0, 0)) {
            return static_cast<int>(i);
        }
    }
    for (std::size_t i = 0; i < hosts.size(); ++i) {
        if (hosts[i].hasGeometry && hosts[i].bounds.valid()) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

inline int primaryLocalIndex(const std::vector<LocalDisplay>& locals)
{
    if (locals.empty()) {
        return -1;
    }
    for (std::size_t i = 0; i < locals.size(); ++i) {
        if (locals[i].primary) {
            return static_cast<int>(i);
        }
    }
    for (std::size_t i = 0; i < locals.size(); ++i) {
        if (locals[i].bounds.valid() && locals[i].bounds.contains(0, 0)) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

namespace detail {

struct Relation {
    int horizontal = 0; // -1 left, 0 overlap, +1 right (b relative to a)
    int vertical = 0;   // -1 above, 0 overlap, +1 below (b relative to a)

    bool operator==(const Relation& other) const
    {
        return horizontal == other.horizontal && vertical == other.vertical;
    }
};

inline Relation relationBetween(const Rect& a, const Rect& b)
{
    Relation rel;
    if (b.x >= a.x + a.width) {
        rel.horizontal = 1;
    } else if (a.x >= b.x + b.width) {
        rel.horizontal = -1;
    }
    if (b.y >= a.y + a.height) {
        rel.vertical = 1;
    } else if (a.y >= b.y + b.height) {
        rel.vertical = -1;
    }
    return rel;
}

inline double squaredDistance(int ax, int ay, int bx, int by)
{
    const double dx = static_cast<double>(ax) - static_cast<double>(bx);
    const double dy = static_cast<double>(ay) - static_cast<double>(by);
    return dx * dx + dy * dy;
}

inline bool allHostsHaveGeometry(const std::vector<HostDisplay>& hosts)
{
    for (const HostDisplay& host : hosts) {
        if (!host.hasGeometry || !host.bounds.valid()) {
            return false;
        }
    }
    return true;
}

struct TopologySearch {
    const std::vector<HostDisplay>& hosts;
    const std::vector<LocalDisplay>& locals;
    const std::vector<int>& hostOrder;
    std::vector<int>& assign; // host -> local, -1 when unset
    std::vector<bool> used;
    std::vector<std::vector<int>> candidates;

    bool search(std::size_t position)
    {
        if (position == hostOrder.size()) {
            return true;
        }
        const int hostIndex = hostOrder[position];
        for (int localIndex : candidates[static_cast<std::size_t>(hostIndex)]) {
            if (used[static_cast<std::size_t>(localIndex)]) {
                continue;
            }
            bool matches = true;
            for (std::size_t k = 0; k < position; ++k) {
                const int otherHost = hostOrder[k];
                const Relation hostRel =
                    relationBetween(hosts[static_cast<std::size_t>(hostIndex)].bounds,
                                    hosts[static_cast<std::size_t>(otherHost)].bounds);
                const Relation localRel =
                    relationBetween(locals[static_cast<std::size_t>(localIndex)].bounds,
                                    locals[static_cast<std::size_t>(assign[static_cast<std::size_t>(otherHost)])].bounds);
                if (!(hostRel == localRel)) {
                    matches = false;
                    break;
                }
            }
            if (!matches) {
                continue;
            }
            assign[static_cast<std::size_t>(hostIndex)] = localIndex;
            used[static_cast<std::size_t>(localIndex)] = true;
            if (search(position + 1)) {
                return true;
            }
            used[static_cast<std::size_t>(localIndex)] = false;
            assign[static_cast<std::size_t>(hostIndex)] = -1;
        }
        return false;
    }
};

inline void formatPercentEncoded(std::string& out, std::string_view text)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : text) {
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
}

inline int hexValue(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

inline bool decodePercentEncoded(std::string_view text, std::string& out)
{
    out.clear();
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            out.push_back(text[i]);
            continue;
        }
        if (i + 2 >= text.size()) {
            return false;
        }
        const int hi = hexValue(text[i + 1]);
        const int lo = hexValue(text[i + 2]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
    }
    return true;
}

inline bool parseInt(std::string_view text, int& out)
{
    if (text.empty()) {
        return false;
    }
    std::size_t i = 0;
    bool negative = false;
    if (text[i] == '-') {
        negative = true;
        ++i;
        if (i == text.size()) {
            return false;
        }
    }
    long long value = 0;
    for (; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + (c - '0');
        if (value > static_cast<long long>((std::numeric_limits<int>::max)()) + 1) {
            return false;
        }
    }
    if (negative) {
        value = -value;
    }
    if (value < (std::numeric_limits<int>::min)() ||
        value > (std::numeric_limits<int>::max)()) {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

inline std::vector<std::string_view> splitCommas(std::string_view text)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t comma = text.find(',', start);
        const std::size_t end = (comma == std::string_view::npos) ? text.size() : comma;
        fields.push_back(text.substr(start, end - start));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return fields;
}

}  // namespace detail

inline DisplayMapping mapDisplays(const std::vector<HostDisplay>& hosts,
                                  const std::vector<LocalDisplay>& locals)
{
    DisplayMapping mapping;
    mapping.hostToLocal.assign(hosts.size(), -1);
    if (hosts.empty() || locals.empty()) {
        return mapping;
    }

    const int hostPrimary = primaryHostIndex(hosts);
    const int localPrimary = primaryLocalIndex(locals);
    mapping.hostToLocal[static_cast<std::size_t>(hostPrimary)] = localPrimary;

    if (hosts.size() == locals.size() && detail::allHostsHaveGeometry(hosts)) {
        // Equal count: prefer a topology-preserving bijection anchored at the
        // two primary displays. Different resolutions or offsets still match.
        const Rect& hostPrimaryBounds = hosts[static_cast<std::size_t>(hostPrimary)].bounds;
        const Rect& localPrimaryBounds = locals[static_cast<std::size_t>(localPrimary)].bounds;
        const double scaleX = static_cast<double>(localPrimaryBounds.width) /
                              static_cast<double>(hostPrimaryBounds.width);
        const double scaleY = static_cast<double>(localPrimaryBounds.height) /
                              static_cast<double>(hostPrimaryBounds.height);
        const double hostPrimaryCx = hostPrimaryBounds.x + hostPrimaryBounds.width / 2.0;
        const double hostPrimaryCy = hostPrimaryBounds.y + hostPrimaryBounds.height / 2.0;
        const double localPrimaryCx = localPrimaryBounds.x + localPrimaryBounds.width / 2.0;
        const double localPrimaryCy = localPrimaryBounds.y + localPrimaryBounds.height / 2.0;

        auto desiredCenter = [&](int hostIndex) {
            const Rect& r = hosts[static_cast<std::size_t>(hostIndex)].bounds;
            const double hx = r.x + r.width / 2.0;
            const double hy = r.y + r.height / 2.0;
            const double dx = localPrimaryCx + (hx - hostPrimaryCx) * scaleX;
            const double dy = localPrimaryCy + (hy - hostPrimaryCy) * scaleY;
            return std::pair<double, double>(dx, dy);
        };

        std::vector<int> hostOrder;
        hostOrder.push_back(hostPrimary);
        for (std::size_t i = 0; i < hosts.size(); ++i) {
            if (static_cast<int>(i) != hostPrimary) {
                hostOrder.push_back(static_cast<int>(i));
            }
        }

        std::vector<std::vector<int>> candidates(hosts.size());
        for (std::size_t i = 0; i < hosts.size(); ++i) {
            if (static_cast<int>(i) == hostPrimary) {
                candidates[i].push_back(localPrimary);
                continue;
            }
            const auto desired = desiredCenter(static_cast<int>(i));
            std::vector<int> order;
            for (std::size_t li = 0; li < locals.size(); ++li) {
                order.push_back(static_cast<int>(li));
            }
            std::sort(order.begin(), order.end(), [&](int a, int b) {
                const LocalDisplay& la = locals[static_cast<std::size_t>(a)];
                const LocalDisplay& lb = locals[static_cast<std::size_t>(b)];
                const double da = detail::squaredDistance(
                    static_cast<int>(la.bounds.x + la.bounds.width / 2.0),
                    static_cast<int>(la.bounds.y + la.bounds.height / 2.0),
                    static_cast<int>(desired.first), static_cast<int>(desired.second));
                const double db = detail::squaredDistance(
                    static_cast<int>(lb.bounds.x + lb.bounds.width / 2.0),
                    static_cast<int>(lb.bounds.y + lb.bounds.height / 2.0),
                    static_cast<int>(desired.first), static_cast<int>(desired.second));
                if (da != db) {
                    return da < db;
                }
                return a < b;
            });
            candidates[i] = std::move(order);
        }

        std::vector<int> assign(hosts.size(), -1);
        assign[static_cast<std::size_t>(hostPrimary)] = localPrimary;
        std::vector<bool> used(locals.size(), false);
        used[static_cast<std::size_t>(localPrimary)] = true;
        detail::TopologySearch search{hosts, locals, hostOrder, assign, used, candidates};
        if (search.search(1)) {
            mapping.hostToLocal = assign;
            return mapping;
        }
    }

    if (!detail::allHostsHaveGeometry(hosts)) {
        // Geometry is optional in /displaylist. Map in list order when the
        // host cannot report positions.
        std::vector<bool> used(locals.size(), false);
        used[static_cast<std::size_t>(localPrimary)] = true;
        std::size_t nextLocal = 0;
        for (std::size_t i = 0; i < hosts.size(); ++i) {
            if (static_cast<int>(i) == hostPrimary) {
                continue;
            }
            while (nextLocal < locals.size() && used[nextLocal]) {
                ++nextLocal;
            }
            if (nextLocal < locals.size()) {
                mapping.hostToLocal[i] = static_cast<int>(nextLocal);
                used[nextLocal] = true;
            }
        }
        return mapping;
    }

    // Different count or layout: primary to primary, then nearest remaining
    // local display for each host display, chosen globally by distance.
    const Rect& hostPrimaryBounds = hosts[static_cast<std::size_t>(hostPrimary)].bounds;
    const Rect& localPrimaryBounds = locals[static_cast<std::size_t>(localPrimary)].bounds;
    const double scaleX = static_cast<double>(localPrimaryBounds.width) /
                          static_cast<double>(hostPrimaryBounds.width);
    const double scaleY = static_cast<double>(localPrimaryBounds.height) /
                          static_cast<double>(hostPrimaryBounds.height);
    const double hostPrimaryCx = hostPrimaryBounds.x + hostPrimaryBounds.width / 2.0;
    const double hostPrimaryCy = hostPrimaryBounds.y + hostPrimaryBounds.height / 2.0;
    const double localPrimaryCx = localPrimaryBounds.x + localPrimaryBounds.width / 2.0;
    const double localPrimaryCy = localPrimaryBounds.y + localPrimaryBounds.height / 2.0;

    std::vector<bool> localUsed(locals.size(), false);
    localUsed[static_cast<std::size_t>(localPrimary)] = true;
    std::vector<bool> hostMapped(hosts.size(), false);
    hostMapped[static_cast<std::size_t>(hostPrimary)] = true;

    for (;;) {
        double bestDistance = std::numeric_limits<double>::infinity();
        int bestHost = -1;
        int bestLocal = -1;
        for (std::size_t hi = 0; hi < hosts.size(); ++hi) {
            if (hostMapped[hi]) {
                continue;
            }
            const Rect& hr = hosts[hi].bounds;
            const double desiredX = localPrimaryCx +
                                    ((hr.x + hr.width / 2.0) - hostPrimaryCx) * scaleX;
            const double desiredY = localPrimaryCy +
                                    ((hr.y + hr.height / 2.0) - hostPrimaryCy) * scaleY;
            for (std::size_t li = 0; li < locals.size(); ++li) {
                if (localUsed[li]) {
                    continue;
                }
                const Rect& lr = locals[li].bounds;
                const double dist = detail::squaredDistance(
                    static_cast<int>(desiredX), static_cast<int>(desiredY),
                    static_cast<int>(lr.x + lr.width / 2.0),
                    static_cast<int>(lr.y + lr.height / 2.0));
                if (dist < bestDistance) {
                    bestDistance = dist;
                    bestHost = static_cast<int>(hi);
                    bestLocal = static_cast<int>(li);
                }
            }
        }
        if (bestHost < 0 || bestLocal < 0) {
            break;
        }
        mapping.hostToLocal[static_cast<std::size_t>(bestHost)] = bestLocal;
        hostMapped[static_cast<std::size_t>(bestHost)] = true;
        localUsed[static_cast<std::size_t>(bestLocal)] = true;
    }

    return mapping;
}

inline CursorPosition localCursorToHostCursor(
    int localX, int localY,
    const std::vector<HostDisplay>& hosts,
    const std::vector<LocalDisplay>& locals,
    const DisplayMapping& mapping,
    const std::vector<Rect>* extraLocalRects = nullptr,
    const Rect* desktopOverride = nullptr)
{
    CursorPosition result;
    if (hosts.empty() || mapping.hostToLocal.size() != hosts.size()) {
        return result;
    }
    const Rect desktop = (desktopOverride != nullptr && desktopOverride->valid()) ?
                         *desktopOverride : hostDesktopBounds(hosts);
    if (!desktop.valid()) {
        return result;
    }
    result.referenceWidth = desktop.width;
    result.referenceHeight = desktop.height;

    struct Target {
        int hostIndex;
        Rect localRect;
    };
    std::vector<Target> targets;
    for (std::size_t i = 0; i < hosts.size(); ++i) {
        if (!hosts[i].hasGeometry || !hosts[i].bounds.valid()) {
            continue;
        }
        const int localIndex = mapping.hostToLocal[i];
        if (localIndex >= 0 && static_cast<std::size_t>(localIndex) < locals.size() &&
            locals[static_cast<std::size_t>(localIndex)].bounds.valid()) {
            targets.push_back({static_cast<int>(i),
                               locals[static_cast<std::size_t>(localIndex)].bounds});
        } else if (extraLocalRects != nullptr && i < extraLocalRects->size() &&
                   (*extraLocalRects)[i].valid()) {
            targets.push_back({static_cast<int>(i), (*extraLocalRects)[i]});
        }
    }
    if (targets.empty()) {
        return result;
    }

    const Target* chosen = nullptr;
    for (const Target& target : targets) {
        if (target.localRect.contains(localX, localY)) {
            chosen = &target;
            break;
        }
    }

    auto clampedPoint = [](const Rect& r, int px, int py) {
        return std::pair<int, int>(
            (std::max)(r.x, (std::min)(px, r.x + r.width - 1)),
            (std::max)(r.y, (std::min)(py, r.y + r.height - 1)));
    };

    if (chosen == nullptr) {
        // Cursor in a gap or outside every mapped display: clamp to the
        // nearest display edge so drags still produce a valid position.
        double bestDistance = std::numeric_limits<double>::infinity();
        for (const Target& target : targets) {
            const auto clamped = clampedPoint(target.localRect, localX, localY);
            const double dist = detail::squaredDistance(localX, localY,
                                                        clamped.first, clamped.second);
            if (dist < bestDistance) {
                bestDistance = dist;
                chosen = &target;
            }
        }
    }
    if (chosen == nullptr) {
        return result;
    }

    const auto clamped = clampedPoint(chosen->localRect, localX, localY);
    const HostDisplay& host = hosts[static_cast<std::size_t>(chosen->hostIndex)];
    const Rect& lr = chosen->localRect;
    const Rect& hr = host.bounds;

    const int64_t scaledX =
        (static_cast<int64_t>(clamped.first - lr.x) * hr.width) / lr.width;
    const int64_t scaledY =
        (static_cast<int64_t>(clamped.second - lr.y) * hr.height) / lr.height;
    int hostX = hr.x + static_cast<int>(scaledX);
    int hostY = hr.y + static_cast<int>(scaledY);
    hostX = (std::max)(hr.x, (std::min)(hostX, hr.x + hr.width - 1));
    hostY = (std::max)(hr.y, (std::min)(hostY, hr.y + hr.height - 1));

    result.x = (std::max)(0, (std::min)(hostX - desktop.x, desktop.width - 1));
    result.y = (std::max)(0, (std::min)(hostY - desktop.y, desktop.height - 1));
    result.valid = true;
    return result;
}

// Fallback conversion using only the pinned launch assignment. Used when the
// host returned <ProductivityDisplay> but /displaylist failed later.
inline CursorPosition localCursorToVirtualDesktop(
    int localX, int localY,
    const Rect& localRect,
    const HostDisplayAssignment& assignment)
{
    CursorPosition result;
    if (!assignment.present || !localRect.valid() ||
        !assignment.bounds.valid() || !assignment.desktop.valid()) {
        return result;
    }
    const int lx = (std::max)(localRect.x, (std::min)(localX, localRect.x + localRect.width - 1));
    const int ly = (std::max)(localRect.y, (std::min)(localY, localRect.y + localRect.height - 1));
    const int64_t scaledX =
        (static_cast<int64_t>(lx - localRect.x) * assignment.bounds.width) / localRect.width;
    const int64_t scaledY =
        (static_cast<int64_t>(ly - localRect.y) * assignment.bounds.height) / localRect.height;
    int hostX = assignment.bounds.x + static_cast<int>(scaledX);
    int hostY = assignment.bounds.y + static_cast<int>(scaledY);
    hostX = (std::max)(assignment.bounds.x,
                     (std::min)(hostX, assignment.bounds.x + assignment.bounds.width - 1));
    hostY = (std::max)(assignment.bounds.y,
                     (std::min)(hostY, assignment.bounds.y + assignment.bounds.height - 1));
    result.x = (std::max)(0, (std::min)(hostX - assignment.desktop.x,
                                    assignment.desktop.width - 1));
    result.y = (std::max)(0, (std::min)(hostY - assignment.desktop.y,
                                    assignment.desktop.height - 1));
    result.referenceWidth = assignment.desktop.width;
    result.referenceHeight = assignment.desktop.height;
    result.valid = true;
    return result;
}

inline std::string serializeDisplayMap(const std::vector<HostDisplay>& hosts,
                                       const std::vector<LocalDisplay>& locals,
                                       const DisplayMapping& mapping)
{
    std::string out = "v1";
    for (const LocalDisplay& local : locals) {
        out += "|L";
        out += std::to_string(local.index);
        out += "," + std::to_string(local.bounds.x);
        out += "," + std::to_string(local.bounds.y);
        out += "," + std::to_string(local.bounds.width);
        out += "," + std::to_string(local.bounds.height);
        out += "," + std::string(local.primary ? "1" : "0");
    }
    for (std::size_t i = 0; i < hosts.size(); ++i) {
        const HostDisplay& host = hosts[i];
        const int localIndex =
            i < mapping.hostToLocal.size() ? mapping.hostToLocal[i] : -1;
        out += "|H";
        detail::formatPercentEncoded(out, host.id);
        out += ",";
        detail::formatPercentEncoded(out, host.name);
        out += "," + std::to_string(host.bounds.x);
        out += "," + std::to_string(host.bounds.y);
        out += "," + std::to_string(host.bounds.width);
        out += "," + std::to_string(host.bounds.height);
        out += "," + std::to_string(host.rotation);
        out += "," + std::to_string(host.refreshX100);
        out += "," + std::string(host.hdr ? "1" : "0");
        out += "," + std::string(host.primary ? "1" : "0");
        out += "," + std::string(host.active ? "1" : "0");
        out += "," + std::string(host.hasGeometry ? "1" : "0");
        out += "," + std::to_string(localIndex);
    }
    return out;
}

inline bool parseDisplayMap(std::string_view text,
                            std::vector<HostDisplay>& hosts,
                            std::vector<LocalDisplay>& locals,
                            DisplayMapping& mapping,
                            std::string* error = nullptr)
{
    auto fail = [error](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };

    if (text.substr(0, 2) != "v1" ||
        (text.size() > 2 && text[2] != '|')) {
        return fail("Display map must start with v1");
    }
    if (text.size() == 2) {
        hosts.clear();
        locals.clear();
        mapping.hostToLocal.clear();
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }

    std::vector<HostDisplay> parsedHosts;
    std::vector<LocalDisplay> parsedLocals;
    std::vector<int> parsedMapping;

    std::size_t pos = 3;
    while (pos <= text.size()) {
        const std::size_t bar = text.find('|', pos);
        const std::size_t end = (bar == std::string_view::npos) ? text.size() : bar;
        const std::string_view entry = text.substr(pos, end - pos);
        if (entry.empty()) {
            return fail("Display map contains an empty entry");
        }
        const std::vector<std::string_view> fields = detail::splitCommas(entry.substr(1));
        if (entry[0] == 'L') {
            if (fields.size() != 6) {
                return fail("Invalid local display entry in display map");
            }
            LocalDisplay local;
            int boolValue = 0;
            if (!detail::parseInt(fields[0], local.index) ||
                !detail::parseInt(fields[1], local.bounds.x) ||
                !detail::parseInt(fields[2], local.bounds.y) ||
                !detail::parseInt(fields[3], local.bounds.width) ||
                !detail::parseInt(fields[4], local.bounds.height) ||
                !detail::parseInt(fields[5], boolValue)) {
                return fail("Invalid number in local display entry");
            }
            local.primary = boolValue != 0;
            parsedLocals.push_back(local);
        } else if (entry[0] == 'H') {
            if (fields.size() != 13) {
                return fail("Invalid host display entry in display map");
            }
            HostDisplay host;
            if (!detail::decodePercentEncoded(fields[0], host.id) ||
                !detail::decodePercentEncoded(fields[1], host.name)) {
                return fail("Invalid encoded display name in display map");
            }
            if (host.id.empty()) {
                return fail("Host display id is empty in display map");
            }
            int hdrValue = 0;
            int primaryValue = 0;
            int activeValue = 0;
            int geometryValue = 0;
            int localIndex = -1;
            if (!detail::parseInt(fields[2], host.bounds.x) ||
                !detail::parseInt(fields[3], host.bounds.y) ||
                !detail::parseInt(fields[4], host.bounds.width) ||
                !detail::parseInt(fields[5], host.bounds.height) ||
                !detail::parseInt(fields[6], host.rotation) ||
                !detail::parseInt(fields[7], host.refreshX100) ||
                !detail::parseInt(fields[8], hdrValue) ||
                !detail::parseInt(fields[9], primaryValue) ||
                !detail::parseInt(fields[10], activeValue) ||
                !detail::parseInt(fields[11], geometryValue) ||
                !detail::parseInt(fields[12], localIndex)) {
                return fail("Invalid number in host display entry");
            }
            host.hdr = hdrValue != 0;
            host.primary = primaryValue != 0;
            host.active = activeValue != 0;
            host.hasGeometry = geometryValue != 0;
            parsedHosts.push_back(host);
            parsedMapping.push_back(localIndex);
        } else {
            return fail("Unknown display map entry type");
        }
        if (bar == std::string_view::npos) {
            break;
        }
        pos = bar + 1;
    }

    for (int localIndex : parsedMapping) {
        if (localIndex < -1 ||
            (localIndex >= 0 && static_cast<std::size_t>(localIndex) >= parsedLocals.size())) {
            return fail("Display map local display index is out of range");
        }
    }

    hosts = std::move(parsedHosts);
    locals = std::move(parsedLocals);
    mapping.hostToLocal = std::move(parsedMapping);
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

}  // namespace productivity
