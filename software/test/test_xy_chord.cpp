// Host tests for the X+Y remote-enable chord (src/XyChord.h).
//   g++ -std=c++17 -Wall -Wsign-compare -Werror -O2 -o build/test_xy_chord test_xy_chord.cpp
#include <cstdio>
#include <cstring>
#include "../src/XyChord.h"

using namespace XyChord;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static Inputs In(bool x, bool y, Refusal r = OK, bool app_ok = true) {
  Inputs i; i.x = x; i.y = y; i.refusal = r; i.app_ok = app_ok; return i;
}

// Drives the tracker like Main.cpp does: every action is answered at once.
struct Rig {
  Tracker t;
  int polls = 0, remotes = 0, disables = 0;
  uint32_t poll_at = 0, remote_at = 0, disable_at = 0;
  int bus_err = 0;           // what the "bus" answers
  int fail_polls = 0;        // refuse this many POLL_DONE sends first
  int order[16]; int n = 0;
  Action Step(uint32_t now, const Inputs &in) {
    const Action a = t.Update(now, in);
    if (a == SEND_POLL_DONE) {
      int err = fail_polls > 0 ? (--fail_polls, -1) : bus_err;
      if (err == 0) { polls++; poll_at = now; order[n++] = 1; }
      t.Sent(now, a, err);
    } else if (a == SEND_REMOTE_ENABLE) {
      if (bus_err == 0) { remotes++; remote_at = now; order[n++] = 2; }
      t.Sent(now, a, bus_err);
    } else if (a == SEND_REMOTE_DISABLE) {
      if (bus_err == 0) { disables++; disable_at = now; order[n++] = 3; }
      t.Sent(now, a, bus_err);
    }
    return a;
  }
  // hold both buttons from t0 for ms, 1 ms steps
  void Hold(uint32_t t0, uint32_t ms, bool x = true, bool y = true, Refusal r = OK) {
    for (uint32_t k = 0; k <= ms; ++k) Step(t0 + k, In(x, y, r));
  }
};

static void boundary() {
  Rig a;
  a.Hold(1000, 599);                      // down 599 ms: nothing
  CHECK(a.polls == 0);
  Rig b;
  b.Hold(1000, 600);                      // 600 ms: fires
  CHECK(b.polls == 1);
}

static void single_buttons() {
  Rig x; x.Hold(0, 5000, true, false);
  CHECK(x.polls == 0 && x.remotes == 0 && !x.t.Busy());
  Rig y; y.Hold(0, 5000, false, true);
  CHECK(y.polls == 0 && y.remotes == 0);
  // X held, Y arrives late: the timer starts when BOTH are down.
  Rig z;
  z.Hold(0, 2000, true, false);
  z.Hold(2001, 599);
  CHECK(z.polls == 0);
  z.Step(2001 + 600, In(true, true));
  CHECK(z.polls == 1);
}

static void bounce_resets() {
  Rig a;
  a.Hold(0, 400);
  a.Step(401, In(true, false));           // Y lets go
  a.Hold(402, 400);                        // 400 more: still short of 600 from the new press
  CHECK(a.polls == 0);
}

static void frames_in_order_with_delay() {
  Rig a;
  a.Hold(0, 2000);
  CHECK(a.polls == 1 && a.remotes == 1);
  CHECK(a.order[0] == 1 && a.order[1] == 2);
  CHECK(a.poll_at == 600);
  CHECK(a.remote_at - a.poll_at == kGapMs);
  CHECK(a.t.TakeLogged() && !a.t.TakeLogged());
  CHECK(a.t.Message() == MSG_SENT);
  char rows[2][kCols + 1]; a.t.Rows(rows);
  CHECK(strstr(rows[0], "REMOTE ON") != nullptr && strstr(rows[1], "ALL MODULES") != nullptr);
}

static void no_resend_while_held_and_rearm() {
  Rig a;
  a.Hold(0, 10000);
  CHECK(a.polls == 1 && a.remotes == 1);
  a.Step(10001, In(false, true));          // release X
  a.Hold(10002, 599);
  CHECK(a.polls == 1);                     // the re-hold is still short
  a.Hold(10002, 2000);
  CHECK(a.polls == 2 && a.remotes == 1 && a.disables == 1);   // toggle: 2nd hold = poll + disable
  a.Step(20000, In(false, false));
  a.Hold(20001, 1000);
  CHECK(a.polls == 3 && a.remotes == 2 && a.disables == 1);   // 3rd = enable again
}

static void refusals() {
  const Refusal rs[] = { FW_CARD, CAL_RUN, MASTER_BUSY };
  const Msg ms[] = { MSG_REF_FW, MSG_REF_CAL, MSG_REF_MASTER };
  for (int i = 0; i < 3; ++i) {
    Rig a;
    a.Hold(0, 3000, true, true, rs[i]);
    CHECK(a.polls == 0 && a.remotes == 0);
    CHECK(a.t.Message() == ms[i] || !a.t.MessageActive(3000));
    Rig b;
    b.Hold(0, 700, true, true, rs[i]);
    CHECK(b.t.MessageActive(700) && b.t.Message() == ms[i]);
    char rows[2][kCols + 1]; b.t.Rows(rows);
    CHECK(strstr(rows[0], "NOT SENT") != nullptr);
    // the refused hold does not fire later once the refusal clears while still held
    b.Hold(701, 3000);
    CHECK(b.polls == 0);
  }
  // refusal appearing between the two frames: poll went out, remote does not
  Rig c;
  c.Hold(0, 600);
  CHECK(c.polls == 1);
  for (uint32_t k = 601; k < 1500; ++k) c.Step(k, In(true, true, MASTER_BUSY));
  CHECK(c.remotes == 0 && c.t.Message() == MSG_PARTIAL);
}

static void quadrants_inactive() {
  Rig a;
  for (uint32_t k = 0; k < 5000; ++k) a.Step(k, In(true, true, OK, false));
  CHECK(a.polls == 0 && !a.t.MessageActive(5000));
  // leaving Quadrants with the buttons still down starts the hold then
  for (uint32_t k = 5000; k < 5599; ++k) a.Step(k, In(true, true));
  CHECK(a.polls == 0);
  a.Step(5600, In(true, true));
  CHECK(a.polls == 1);
}

static void retries_and_give_up() {
  Rig a;
  a.fail_polls = 3;                         // busy for three tries, then free
  a.Hold(0, 3000);
  CHECK(a.polls == 1 && a.remotes == 1);
  CHECK(a.poll_at == 600 + 3 * kRetryMs);
  Rig b;
  b.bus_err = -1;                           // never quiet
  b.Hold(0, 4000);
  CHECK(b.polls == 0 && b.remotes == 0);
  CHECK(b.t.Message() == MSG_BUS_BUSY);
  CHECK(!b.t.TakeLogged());
  CHECK(!b.t.Busy());
  // a poll that went out but a remote that never finds a quiet bus
  Rig c;
  c.Hold(0, 600);
  c.bus_err = -1;
  c.Hold(601, 4000);
  CHECK(c.polls == 1 && c.remotes == 0 && c.t.Message() == MSG_PARTIAL);
}

// Release, then hold again (a fresh hold from t0).
static void Again(Rig &a, uint32_t t0) { a.Step(t0 - 1, In(false, false)); a.Hold(t0, 2000); }

static void toggle_alternates() {
  Rig a;
  CHECK(!a.t.RemoteOn());                   // boots off/unknown
  a.Hold(0, 2000);                          // 1st: enable, as ever
  CHECK(a.polls == 1 && a.remotes == 1 && a.disables == 0 && a.t.RemoteOn());
  const uint32_t first_poll = a.poll_at;
  Again(a, 5000);                           // 2nd: poll-done, then disable
  CHECK(a.polls == 2 && a.remotes == 1 && a.disables == 1 && !a.t.RemoteOn());
  CHECK(a.order[2] == 1 && a.order[3] == 3 && a.n == 4);
  CHECK(a.poll_at > first_poll && a.disable_at - a.poll_at == kGapMs);
  CHECK(a.t.Message() == MSG_OFF_SENT && a.t.TakeLogged());
  char rows[2][kCols + 1]; a.t.Rows(rows);
  CHECK(!strcmp(rows[0], "REMOTE OFF") && !strcmp(rows[1], "ALL MODULES"));
  CHECK(strlen(rows[1]) <= (size_t)kCols);
  Again(a, 10000);                          // 3rd: enable again, poll-done first
  CHECK(a.polls == 3 && a.remotes == 2 && a.disables == 1 && a.t.RemoteOn());
  CHECK(a.order[4] == 1 && a.order[5] == 2);
  Again(a, 15000);                          // 4th: disable
  CHECK(a.disables == 2 && a.polls == 4 && !a.t.RemoteOn());
  // disable: poll ~600 ms after the press, the disable kGapMs later
  Rig b;
  b.Hold(0, 2000); b.Step(2999, In(false, false));
  b.Hold(3000, 899);
  CHECK(b.polls == 2 && b.disables == 0);
  b.Hold(3900, 100);
  CHECK(b.disables == 1 && b.disable_at == b.poll_at + kGapMs);
}

static void refusal_does_not_flip() {
  Rig a;
  a.Hold(0, 2000);                          // on
  a.Step(2999, In(false, false));
  a.Hold(3000, 1000, true, true, FW_CARD);  // refused disable
  CHECK(a.disables == 0 && a.polls == 1 && a.t.RemoteOn() && a.t.Message() == MSG_REF_FW);
  a.Step(4999, In(false, false));
  a.Hold(5000, 1000);                       // retry: still a disable
  CHECK(a.disables == 1 && a.polls == 2 && !a.t.RemoteOn());
  // refusal on an ENABLE hold: stays off, next hold still enables
  Rig b;
  b.Hold(0, 1000, true, true, CAL_RUN);
  CHECK(b.polls == 0 && !b.t.RemoteOn());
  b.Step(1999, In(false, false)); b.Hold(2000, 2000);
  CHECK(b.polls == 1 && b.remotes == 1 && b.disables == 0 && b.t.RemoteOn());
  // refusal while the disable poll is still retrying names the refusal
  Rig c;
  c.Hold(0, 2000); c.Step(2999, In(false, false));
  c.bus_err = -1;
  c.Hold(3000, 700);
  for (uint32_t k = 3701; k < 4000; ++k) c.Step(k, In(true, true, MASTER_BUSY));
  CHECK(c.disables == 0 && c.polls == 1 && c.t.RemoteOn() && c.t.Message() == MSG_REF_MASTER);
  // refusal between the OFF leg's poll and its disable: partial, still on
  Rig e;
  e.Hold(0, 2000); e.Step(2999, In(false, false));
  e.Hold(3000, 600);
  CHECK(e.polls == 2);
  for (uint32_t k = 3601; k < 4500; ++k) e.Step(k, In(true, true, MASTER_BUSY));
  CHECK(e.disables == 0 && e.t.RemoteOn() && e.t.Message() == MSG_PARTIAL);
}

static void failed_send_does_not_flip() {
  // failed DISABLE (bus never quiet): state stays on, message says so
  Rig a;
  a.Hold(0, 2000);
  a.Step(2999, In(false, false));
  a.bus_err = -1;
  a.Hold(3000, 4000);
  CHECK(a.disables == 0 && a.polls == 1 && a.t.RemoteOn() && a.t.Message() == MSG_BUS_BUSY && !a.t.Busy());
  char rows[2][kCols + 1]; a.t.Rows(rows);
  CHECK(strstr(rows[0], "NOT SENT") && strstr(rows[1], "poll done"));
  a.bus_err = 0;
  a.Step(7999, In(false, false)); a.Hold(8000, 1000);
  CHECK(a.disables == 1 && !a.t.RemoteOn());   // next hold retried the disable
  // failed ENABLE (poll never goes out): state stays off, next hold enables
  Rig b;
  b.bus_err = -1;
  b.Hold(0, 4000);
  CHECK(!b.t.RemoteOn());
  b.bus_err = 0; b.Step(4999, In(false, false)); b.Hold(5000, 2000);
  CHECK(b.polls == 1 && b.remotes == 1 && b.t.RemoteOn());
  // enable whose REMOTE frame fails after the poll went out: still off
  Rig c;
  c.Hold(0, 600);
  c.bus_err = -1;
  c.Hold(601, 4000);
  CHECK(c.polls == 1 && c.remotes == 0 && !c.t.RemoteOn());
  // OFF leg: poll goes out, then the disable never finds a quiet bus: partial, still on
  Rig f;
  f.Hold(0, 2000); f.Step(2999, In(false, false));
  f.Hold(3000, 600);
  f.bus_err = -1;
  f.Hold(3601, 4000);
  CHECK(f.polls == 2 && f.disables == 0 && f.t.RemoteOn() && f.t.Message() == MSG_PARTIAL);
  f.t.Rows(rows);
  CHECK(strstr(rows[0], "REMOTE NOT SENT") && strstr(rows[1], "poll done sent only"));
  f.bus_err = 0;
  f.Step(8999, In(false, false)); f.Hold(9000, 1500);
  CHECK(f.disables == 1 && !f.t.RemoteOn());   // next hold retried the whole OFF leg
  // disable retried through busy tries, then sent
  Rig d;
  d.Hold(0, 2000); d.Step(2999, In(false, false));
  d.bus_err = -1;
  d.Hold(3000, 700);
  d.bus_err = 0;
  d.Hold(3701, 1500);
  CHECK(d.disables == 1 && !d.t.RemoteOn());
}

static void message_expires() {
  Rig a;
  a.Hold(0, 2000);
  const uint32_t at = a.remote_at;
  CHECK(a.t.MessageActive(at + kMsgMs - 1));
  CHECK(!a.t.MessageActive(at + kMsgMs));
}

int main() {
  boundary(); single_buttons(); bounce_resets(); frames_in_order_with_delay();
  no_resend_while_held_and_rearm(); refusals(); quadrants_inactive();
  retries_and_give_up(); message_expires();
  toggle_alternates(); refusal_does_not_flip(); failed_send_does_not_flip();
  printf("test_xy_chord: %d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
