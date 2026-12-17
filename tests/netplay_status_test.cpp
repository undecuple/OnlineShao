#include <cstdio>
#include <string>
#include "netplay/status_text.h"

// The online status line: its words and the ping measurement. Pure code, no sockets, no ImGui.
using namespace openshao::netplay::status;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}
static void CheckText(const std::string& got, const std::string& want, const char* what) {
    if (got != want) { std::printf("FAIL: %s: got \"%s\", want \"%s\"\n", what, got.c_str(), want.c_str()); ++failures; }
}

static void Summaries() {
    View view;
    view.delay = 2;
    CheckText(Summary(view), "Online \xC2\xB7 P1 \xC2\xB7 direct \xC2\xB7 ping -- \xC2\xB7 delay 2", "host, direct, ping unknown");
    view.player = 2;
    view.relay = true;
    view.ping_ms = 87;
    view.delay = 4;
    CheckText(Summary(view), "Online \xC2\xB7 P2 \xC2\xB7 relay \xC2\xB7 ping 87 ms \xC2\xB7 delay 4", "guest, relay, ping known");
    view.ping_ms = 0;
    CheckText(Summary(view), "Online \xC2\xB7 P2 \xC2\xB7 relay \xC2\xB7 ping 0 ms \xC2\xB7 delay 4", "a zero ping is known");
    view.unchecked = true;
    CheckText(Summary(view), "Online \xC2\xB7 P2 \xC2\xB7 relay \xC2\xB7 ping 0 ms \xC2\xB7 delay 4 \xC2\xB7 unchecked", "an unchecked session says so");
    view.unchecked = false;
}

static void Warnings() {
    CheckText(Waiting(0), "", "not waiting");
    CheckText(Waiting(250), "", "250 ms is not yet a warning");
    CheckText(Waiting(251), "Waiting for the other player... 0 s", "just over 250 ms");
    CheckText(Waiting(3400), "Waiting for the other player... 3 s", "3.4 s counts 3");
    CheckText(Waiting(10000), "Waiting for the other player... 10 s", "the timeout");
    CheckText(Waiting(15000), "Waiting for the other player... 10 s", "capped at the timeout");
    CheckText(Desync(0), "", "no desync");
    CheckText(Desync(600), "desync at frame 600", "desync");
}

static void Ping() {
    PingMeter meter;
    Check(meter.Ms() == -1, "unknown before any ack");
    meter.Sent(2, 1000);
    meter.Sent(3, 1016);
    meter.Sent(3, 1030);  // a resend: not a new frame
    Check(meter.Ms() == -1, "unknown until the peer acks");
    meter.Acked(2, 1040);  // nothing of ours below 2: no sample
    Check(meter.Ms() == -1, "an ack below the first frame teaches nothing");
    meter.Acked(3, 1050);  // frame 2 acked: 50 ms
    Check(meter.Ms() == 50, "one sample");
    meter.Acked(3, 1060);  // the same ack again
    Check(meter.Ms() == 50, "a repeated ack adds no sample");
    meter.Acked(4, 1090);  // frame 3 acked: 74 ms; the minimum stays 50
    Check(meter.Ms() == 50, "the smallest of the recent samples");
    meter.Sent(4, 2000);
    meter.Sent(5, 2016);
    meter.Acked(6, 2040);  // two frames at once: the newest one counts, 24 ms
    Check(meter.Ms() == 24, "a batch ack takes the newest frame");
}

static void PingWindow() {
    PingMeter meter;
    uint32_t frame = 1;
    int64_t now = 0;
    meter.Sent(frame, now);
    meter.Acked(frame + 1, now + 20);
    Check(meter.Ms() == 20, "first sample");
    // After the window, a slower link replaces the old minimum.
    for (size_t i = 0; i < PingMeter::kWindow; ++i) {
        ++frame;
        now += 16;
        meter.Sent(frame, now);
        meter.Acked(frame + 1, now + 80);
    }
    Check(meter.Ms() == 80, "old samples leave the window");
    // A peer that never answers does not grow the pending list without limit, and the clock never goes backwards.
    PingMeter silent;
    for (uint32_t f = 1; f <= 1000; ++f) silent.Sent(f, f);
    silent.Acked(2000, 500);  // a sample from before the send is clamped to 0
    Check(silent.Ms() == 0, "a negative sample is clamped");
}

int main() {
    Summaries();
    Warnings();
    Ping();
    PingWindow();
    if (failures) { std::printf("%u failures\n", failures); return 1; }
    std::puts("netplay_status ok");
    return 0;
}
