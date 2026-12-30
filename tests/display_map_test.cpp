#include "streaming/displaymap.h"

#include <cstdio>
#include <string>
#include <vector>

static int s_Failures = 0;

#define CHECK(expr) \
    do { \
        if (!(expr)) { \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            s_Failures++; \
        } \
    } while (0)

using namespace productivity;

static HostDisplay host(const char* id, const char* name,
                        int x, int y, int width, int height,
                        bool primary = false, int rotation = 0,
                        bool active = false)
{
    HostDisplay h;
    h.id = id;
    h.name = name ? name : id;
    h.bounds = {x, y, width, height};
    h.rotation = rotation;
    h.primary = primary;
    h.active = active;
    h.hasGeometry = true;
    return h;
}

static LocalDisplay local(int index, int x, int y, int width, int height,
                          bool primary = false)
{
    LocalDisplay l;
    l.index = index;
    l.bounds = {x, y, width, height};
    l.primary = primary;
    return l;
}

static void equalLayoutsMapByPosition()
{
    {
        std::vector<HostDisplay> hosts = {
            host("left", "Left", -1920, 0, 1920, 1080, false),
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, -1920, 0, 1920, 1080, false),
            local(1, 0, 0, 1920, 1080, true),
            local(2, 1920, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal.size() == 3);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 1);
        CHECK(m.hostToLocal[2] == 2);
    }
    {
        // Host and local arrays are reordered and have different IDs; layout matches.
        std::vector<HostDisplay> hosts = {
            host("host-right", "Right", 1920, 0, 1920, 1080, false),
            host("host-main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals = {
            local(7, 0, 0, 2560, 1440, true),
            local(3, 2560, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 1);
        CHECK(m.hostToLocal[1] == 0);
    }
    {
        // Same topology at higher resolution: maps by relative position.
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 3840, 2160, true),
            local(1, 3840, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 1);
    }
}

static void fewerLocalMonitors()
{
    {
        std::vector<HostDisplay> hosts = {
            host("left", "Left", -1920, 0, 1920, 1080, false),
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[1] == 0);
        CHECK(m.hostToLocal[0] == -1);
        CHECK(m.hostToLocal[2] == -1);
    }
    {
        // The right host monitor is closest to the remaining right local monitor.
        std::vector<HostDisplay> hosts = {
            host("left", "Left", -1920, 0, 1920, 1080, false),
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, 1920, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[1] == 0);
        CHECK(m.hostToLocal[2] == 1);
        CHECK(m.hostToLocal[0] == -1);
    }
    {
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == -1);
    }
    {
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals;
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == -1);
    }
}

static void moreLocalMonitors()
{
    {
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, 1920, 0, 1920, 1080, false),
            local(2, 3840, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 1);
    }
    {
        // A single host display always maps to the local primary.
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, 1920, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
    }
    {
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, -1920, 0, 1920, 1080, false),
            local(2, 1920, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 2);
    }
}

static void rotatedAndStackedMonitors()
{
    {
        // Stacked monitors with different resolutions still match by topology.
        std::vector<HostDisplay> hosts = {
            host("top", "Top", 0, -1080, 1920, 1080, false),
            host("main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals = {
            local(4, 0, 0, 2560, 1440, true),
            local(2, 0, -1080, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[1] == 0);
        CHECK(m.hostToLocal[0] == 1);
    }
    {
        // Rotated portrait monitor to the left of the primary.
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("portrait", "Portrait", -1080, 0, 1080, 1920, false, 90),
        };
        std::vector<LocalDisplay> locals = {
            local(0, -1080, 0, 1080, 1920, false),
            local(1, 0, 0, 1920, 1080, true),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 1);
        CHECK(m.hostToLocal[1] == 0);
    }
    {
        // Rotated monitor below the primary, host/local orders swapped.
        std::vector<HostDisplay> hosts = {
            host("below", "Below", 0, 1080, 1080, 1920, false, 270),
            host("main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals = {
            local(1, 0, 0, 2560, 1440, true),
            local(0, 0, 1440, 1080, 1920, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[1] == 0);
        CHECK(m.hostToLocal[0] == 1);
    }
    {
        // Same count but incompatible layout: primary to primary, remaining nearest.
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("top", "Top", 0, -1080, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, -1920, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 1);
    }
}

static void negativeCoordinatesAndMissingGeometry()
{
    {
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("left", "Left", -1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 2560, 1440, true),
            local(1, -2560, 0, 2560, 1440, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 1);
    }
    {
        // Missing geometry in /displaylist: map in list order after the primary.
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("no-geometry", "No geometry", 0, 0, 0, 0, false),
            host("other", "Other", 1920, 0, 1920, 1080, false),
        };
        hosts[1].hasGeometry = false;
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, 1920, 0, 1920, 1080, false),
            local(2, 3840, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 1);
        CHECK(m.hostToLocal[2] == 2);

        CursorPosition c = localCursorToHostCursor(10, 10, hosts, locals, m);
        CHECK(c.valid);
        CHECK(c.referenceWidth == 3840);
        CHECK(c.referenceHeight == 1080);
    }
}

static void cursorConversionEdgesCornersAndGaps()
{
    {
        // Negative desktop origin: left monitor starts at x = -1920.
        std::vector<HostDisplay> hosts = {
            host("left", "Left", -1920, 0, 1920, 1080, false),
            host("main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, -1920, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 1);
        CHECK(m.hostToLocal[1] == 0);

        CursorPosition c = localCursorToHostCursor(-1920, 0, hosts, locals, m);
        CHECK(c.valid);
        CHECK(c.referenceWidth == 3840);
        CHECK(c.referenceHeight == 1080);
        CHECK(c.x == 0);
        CHECK(c.y == 0);

        c = localCursorToHostCursor(-1, 0, hosts, locals, m);
        CHECK(c.valid && c.x == 1919 && c.y == 0);

        c = localCursorToHostCursor(-1, 1079, hosts, locals, m);
        CHECK(c.valid && c.x == 1919 && c.y == 1079);

        c = localCursorToHostCursor(0, 0, hosts, locals, m);
        CHECK(c.valid && c.x == 1920 && c.y == 0);

        c = localCursorToHostCursor(1919, 0, hosts, locals, m);
        CHECK(c.valid && c.x == 3839 && c.y == 0);

        c = localCursorToHostCursor(1919, 1079, hosts, locals, m);
        CHECK(c.valid && c.x == 3839 && c.y == 1079);

        // Centers.
        c = localCursorToHostCursor(-960, 540, hosts, locals, m);
        CHECK(c.valid && c.x == 960 && c.y == 540);
        c = localCursorToHostCursor(960, 540, hosts, locals, m);
        CHECK(c.valid && c.x == 2880 && c.y == 540);

        // Out-of-bounds points clamp to the nearest edge.
        c = localCursorToHostCursor(-5000, 500, hosts, locals, m);
        CHECK(c.valid && c.x == 0 && c.y == 500);
        c = localCursorToHostCursor(5000, 500, hosts, locals, m);
        CHECK(c.valid && c.x == 3839 && c.y == 500);
    }
    {
        // Scaled local display 2560x1440 showing a 1920x1080 host display.
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 2560, 1440, true),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CursorPosition c = localCursorToHostCursor(0, 0, hosts, locals, m);
        CHECK(c.valid && c.x == 0 && c.y == 0 && c.referenceWidth == 1920 && c.referenceHeight == 1080);
        c = localCursorToHostCursor(2559, 1439, hosts, locals, m);
        CHECK(c.valid && c.x == 1919 && c.y == 1079);
        c = localCursorToHostCursor(1280, 720, hosts, locals, m);
        CHECK(c.valid && c.x == 960 && c.y == 540);
    }
    {
        // Gap between local monitors clamps to the closest monitor edge.
        std::vector<HostDisplay> hosts = {
            host("main", "Main", 0, 0, 1920, 1080, true),
            host("right", "Right", 1920, 0, 1920, 1080, false),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 1920, 1080, true),
            local(1, 3000, 0, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 0);
        CHECK(m.hostToLocal[1] == 1);

        CursorPosition c = localCursorToHostCursor(2000, 500, hosts, locals, m);
        CHECK(c.valid && c.x == 1919 && c.y == 500);
        c = localCursorToHostCursor(2900, 500, hosts, locals, m);
        CHECK(c.valid && c.x == 1920 && c.y == 500);
        c = localCursorToHostCursor(2460, 500, hosts, locals, m);
        // 2460 is 540 px after the left monitor and 540 px before the right one.
        CHECK(c.valid && (c.x == 1919 || c.x == 1920));
    }
    {
        // Stacked layout: cursor crosses the horizontal seam.
        std::vector<HostDisplay> hosts = {
            host("top", "Top", 0, -1080, 1920, 1080, false),
            host("main", "Main", 0, 0, 1920, 1080, true),
        };
        std::vector<LocalDisplay> locals = {
            local(0, 0, 0, 2560, 1440, true),
            local(1, 0, -1080, 1920, 1080, false),
        };
        DisplayMapping m = mapDisplays(hosts, locals);
        CHECK(m.hostToLocal[0] == 1);
        CHECK(m.hostToLocal[1] == 0);

        CursorPosition c = localCursorToHostCursor(960, -1, hosts, locals, m);
        CHECK(c.valid && c.x == 960 && c.y == 1079);
        c = localCursorToHostCursor(960, 0, hosts, locals, m);
        CHECK(c.valid && c.x == 720 && c.y == 1080);
    }
}

static void serializationRoundTrip()
{
    std::vector<HostDisplay> hosts = {
        host("\\\\.\\DISPLAY1", "Work & Play, 100% | main", -1920, -1080, 1920, 1080, true, 90, true),
        host("HDMI 2", "Studio", 0, 0, 2560, 1440, false, 270, false),
    };
    hosts[0].hdr = true;
    hosts[0].refreshX100 = 5994;
    hosts[1].hasGeometry = false;
    hosts[1].bounds = {0, 0, 0, 0};
    std::vector<LocalDisplay> locals = {
        local(2, 0, 0, 2560, 1440, true),
        local(5, -1920, 0, 1920, 1080, false),
    };
    DisplayMapping mapping;
    mapping.hostToLocal = {1, -1};

    const std::string text = serializeDisplayMap(hosts, locals, mapping);
    CHECK(text.rfind("v1|", 0) == 0);
    CHECK(text.find(' ') == std::string::npos);

    std::vector<HostDisplay> parsedHosts;
    std::vector<LocalDisplay> parsedLocals;
    DisplayMapping parsedMapping;
    std::string error;
    CHECK(parseDisplayMap(text, parsedHosts, parsedLocals, parsedMapping, &error));
    CHECK(error.empty());
    CHECK(parsedHosts.size() == 2);
    CHECK(parsedLocals.size() == 2);
    CHECK(parsedMapping.hostToLocal.size() == 2);
    CHECK(parsedHosts[0].id == hosts[0].id);
    CHECK(parsedHosts[0].name == hosts[0].name);
    CHECK(parsedHosts[0].bounds.x == -1920 && parsedHosts[0].bounds.y == -1080);
    CHECK(parsedHosts[0].rotation == 90);
    CHECK(parsedHosts[0].refreshX100 == 5994);
    CHECK(parsedHosts[0].hdr);
    CHECK(parsedHosts[0].primary);
    CHECK(parsedHosts[0].active);
    CHECK(parsedHosts[1].id == hosts[1].id);
    CHECK(parsedHosts[1].name == hosts[1].name);
    CHECK(!parsedHosts[1].hasGeometry);
    CHECK(parsedLocals[0].index == 2 && parsedLocals[0].primary);
    CHECK(parsedLocals[1].index == 5 && !parsedLocals[1].primary);
    CHECK(parsedMapping.hostToLocal[0] == 1);
    CHECK(parsedMapping.hostToLocal[1] == -1);

    const std::string empty = serializeDisplayMap({}, {}, DisplayMapping{});
    CHECK(parseDisplayMap(empty, parsedHosts, parsedLocals, parsedMapping, &error));
    CHECK(parsedHosts.empty() && parsedLocals.empty() && parsedMapping.hostToLocal.empty());

    const char* invalid[] = {
        "",
        "v2|",
        "v1|",
        "v1|L0,0,0,1920,1080",
        "v1|L0,0,0,1920,1080,1|Hid,name,0,0,1920,1080,0,0,0,1,0,1,3",
        "v1|L0,0,0,1920,1080,1|H,id,0,0,1920,1080,0,0,0,1,0,1,0",
        "v1|X",
        "v1|Lx,0,0,1920,1080,1",
        "v1|L0,0,0,1920,1080,1|Hid,name,0,0,1920,1080,0,0,0,1,0,1,0,extra",
    };
    for (const char* bad : invalid) {
        std::vector<HostDisplay> h;
        std::vector<LocalDisplay> l;
        DisplayMapping m;
        std::string parseError;
        CHECK(!parseDisplayMap(bad, h, l, m, &parseError));
        CHECK(!parseError.empty());
    }
}

static void bitrateSplit()
{
    auto equal = splitBitrateByPixels({1920LL * 1080, 1920LL * 1080}, 20000, 2000);
    CHECK(equal.size() == 2);
    CHECK(equal[0] == 10000 && equal[1] == 10000);

    auto weighted = splitBitrateByPixels({1920LL * 1080, 3840LL * 2160}, 20000, 2000);
    CHECK(weighted.size() == 2);
    CHECK(weighted[0] == 4000 && weighted[1] == 16000);

    auto floored = splitBitrateByPixels({100, 1000}, 12000, 2000);
    CHECK(floored[0] == 2000);
    CHECK(floored[1] == 10909);

    auto multipleFloors = splitBitrateByPixels({100, 100, 10000}, 7000, 2000);
    CHECK(multipleFloors[0] == 2000);
    CHECK(multipleFloors[1] == 2000);
    CHECK(multipleFloors[2] == 6862);

    auto belowFloor = splitBitrateByPixels({100, 100}, 3000, 2000);
    CHECK(belowFloor[0] == 2000 && belowFloor[1] == 2000);

    auto single = splitBitrateByPixels({100}, 10000, 2000);
    CHECK(single.size() == 1 && single[0] == 10000);
    CHECK(splitBitrateByPixels({}, 10000, 2000).empty());

    auto threeEqual = splitBitrateByPixels({1, 1, 1}, 7000, 2000);
    CHECK(threeEqual.size() == 3);
    for (int value : threeEqual) {
        CHECK(value == 2333);
    }

    // Missing TotalPixels keeps the configured full bitrate.
    CHECK(displayBitrateKbps(30000, 1920LL * 1080, 0, 2000) == 30000);
    // A floor applies when the proportional share is below 2 Mbps.
    CHECK(displayBitrateKbps(10000, 1, 100001, 2000) == 2000);
}

static void primaryAndMapSplitAgree()
{
    const std::vector<int64_t> pixels = {
        1920LL * 1080,
        2560LL * 1440,
        3840LL * 2160,
    };
    int64_t totalPixels = 0;
    for (int64_t p : pixels) {
        totalPixels += p;
    }
    const int totalBitrate = 30000;
    const auto split = splitBitrateByPixels(pixels, totalBitrate, 2000);
    CHECK(split.size() == pixels.size());
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        // No floor applies in this layout; every share exceeds 2 Mbps.
        CHECK(split[i] > 2000);
        CHECK(split[i] == displayBitrateKbps(totalBitrate, pixels[i], totalPixels, 2000));
    }
    // The primary's own formula using TotalPixels matches the children's
    // map-derived split for every display.
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        CHECK(displayBitrateKbps(totalBitrate, pixels[i], totalPixels) == split[i]);
    }

    // The children compute TotalPixels as the sum of their map's displays.
    std::vector<HostDisplay> hosts = {
        host("one", "One", 0, 0, 1920, 1080, true),
        host("two", "Two", 1920, 0, 2560, 1440, false),
        host("three", "Three", 4480, 0, 3840, 2160, false),
    };
    int64_t mapPixels = 0;
    for (const HostDisplay& h : hosts) {
        mapPixels += static_cast<int64_t>(h.bounds.width) * h.bounds.height;
    }
    CHECK(mapPixels == totalPixels);
    const auto mapSplit = splitBitrateByPixels(
        {1920LL * 1080, 2560LL * 1440, 3840LL * 2160}, totalBitrate, 2000);
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        CHECK(displayBitrateKbps(totalBitrate, pixels[i], mapPixels) == mapSplit[i]);
        CHECK(mapSplit[i] == split[i]);
    }
}

static void retryHelpers()
{
    CHECK(busyRetryDelayMs(-1) == -1);
    CHECK(busyRetryDelayMs(0) == 500);
    CHECK(busyRetryDelayMs(19) == 500);
    CHECK(busyRetryDelayMs(20) == -1);
    CHECK(reconnectStaggerMs(-1) == 0);
    CHECK(reconnectStaggerMs(0) == 0);
    CHECK(reconnectStaggerMs(1) == 700);
    CHECK(reconnectStaggerMs(3) == 2100);
}

static void assignmentConversion()
{
    HostDisplayAssignment assignment;
    CHECK(!assignment.present);
    assignment.present = true;
    assignment.id = "\\\\.\\DISPLAY1";
    assignment.bounds = {-1920, 0, 1920, 1080};
    assignment.desktop = {-1920, 0, 3840, 1080};

    Rect localRect = {0, 0, 1920, 1080};
    CursorPosition c = localCursorToVirtualDesktop(0, 0, localRect, assignment);
    CHECK(c.valid);
    CHECK(c.x == 0 && c.y == 0);
    CHECK(c.referenceWidth == 3840 && c.referenceHeight == 1080);

    c = localCursorToVirtualDesktop(1919, 1079, localRect, assignment);
    CHECK(c.valid && c.x == 1919 && c.y == 1079);

    assignment.bounds = {0, 0, 1920, 1080};
    Rect scaledLocal = {0, 0, 2560, 1440};
    c = localCursorToVirtualDesktop(1280, 720, scaledLocal, assignment);
    CHECK(c.valid && c.x == 2880 && c.y == 540);
    CHECK(c.referenceWidth == 3840 && c.referenceHeight == 1080);

    HostDisplayAssignment absent;
    CHECK(!localCursorToVirtualDesktop(10, 10, localRect, absent).valid);

    // Full-map conversion honours the assignment desktop reference.
    std::vector<HostDisplay> hosts = {
        host("main", "Main", 0, 0, 1920, 1080, true),
    };
    std::vector<LocalDisplay> locals = {
        local(0, 0, 0, 2560, 1440, true),
    };
    DisplayMapping m = mapDisplays(hosts, locals);
    Rect desktopOverride = {-1920, 0, 3840, 1080};
    c = localCursorToHostCursor(1280, 720, hosts, locals, m, nullptr, &desktopOverride);
    CHECK(c.valid);
    CHECK(c.x == 960 - (-1920));
    CHECK(c.y == 540);
    CHECK(c.referenceWidth == 3840 && c.referenceHeight == 1080);
}

int main()
{
    equalLayoutsMapByPosition();
    fewerLocalMonitors();
    moreLocalMonitors();
    rotatedAndStackedMonitors();
    negativeCoordinatesAndMissingGeometry();
    cursorConversionEdgesCornersAndGaps();
    serializationRoundTrip();
    bitrateSplit();
    primaryAndMapSplitAgree();
    retryHelpers();
    assignmentConversion();

    if (s_Failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", s_Failures);
        return 1;
    }
    std::puts("display map: 11/11 cases passed");
    return 0;
}
