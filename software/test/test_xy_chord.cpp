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
  int polls = 0, remotes = 0;
  uint32_t poll_at = 0, remote_at = 0;
  int bus_err = 0;           // what the "bus" answers
  int fail_polls = 0;        // refuse this many POLL_DONE sends first
  int order[8]; int n = 0;
  Action Step(uint32_t now, const Inputs &in) {
    const Action a = t.Update(now, in);
    if (a == SEND_POLL_DONE) {
      int err = fail_polls > 0 ? (--fail_polls, -1) : bus_err;
      if (err == 0) { polls++; poll_at = now; order[n++] = 1; }
      t.Sent(now, a, err);
    } else if (a == SEND_REMOTE_ENABLE) {
      if (bus_err == 0) { remotes++; remote_at = now; order[n++] = 2; }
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
  CHECK(strstr(rows[0], "REMOTE ENABLE SENT") != nullptr);
}

static void no_resend_while_held_and_rearm() {
  Rig a;
  a.Hold(0, 10000);
  CHECK(a.polls == 1 && a.remotes == 1);
  a.Step(10001, In(false, true));          // release X
  a.Hold(10002, 599);
  CHECK(a.polls == 1);                     // the re-hold is still short
  a.Hold(10002, 2000);
  CHECK(a.polls == 2 && a.remotes == 2);
  a.Step(20000, In(false, false));
  a.Hold(20001, 1000);
  CHECK(a.polls == 3 && a.remotes == 3);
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
  printf("test_xy_chord: %d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
