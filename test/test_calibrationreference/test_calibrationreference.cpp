#include "ShadeBehaviour.h"
#include <unity.h>
#include <algorithm>
#include <type_traits>
#include <utility>
#include <vector>

// Detection keeps the old baseline runnable: its actual position/restore
// behavior fails the contract rather than stopping at a missing API.
template<class B, class = void> struct HasOutward : std::false_type {};
template<class B> struct HasOutward<B, std::void_t<decltype(std::declval<B &>().outwardPosition(0u))>> : std::true_type {};
template<class B> static float outward(B &b, uint32_t now) {
  if constexpr(HasOutward<B>::value) return b.outwardPosition(now);
  return b.state().currentPos;
}
template<class B, class = void> struct HasReferenceRestore : std::false_type {};
template<class B> struct HasReferenceRestore<B, std::void_t<decltype(std::declval<B &>().restore(0,0,0,0,true))>> : std::true_type {};
template<class B> static void restoreReference(B &b, float position, bool required) {
  if constexpr(HasReferenceRestore<B>::value) b.restore(position,0,70,-1,required);
  else b.restore(position,0,70,-1);
}
template<class B, class = void> struct HasConfirmation : std::false_type {};
template<class B> struct HasConfirmation<B, std::void_t<decltype(std::declval<B &>().confirmEndpoint(false))>> : std::true_type {};
template<class B> static void confirm(B &b, bool closed) {
  if constexpr(HasConfirmation<B>::value) b.confirmEndpoint(closed);
  else b.setPosition(closed ? 100 : 0,-1);
}
struct Sent { somfy_commands command; uint32_t ticket; };
struct ReferenceLink : MotorLink {
  somfy_frame_t &frame;
  uint32_t next = 40;
  std::vector<Sent> sent;
  explicit ReferenceLink(somfy_frame_t &f) : frame(f) {}
  send_result_t send(somfy_commands command, uint8_t repeats, uint8_t step,
                     uint16_t, bool) override {
    frame.cmd = command; frame.bitLength = 56; frame.remoteAddress = 123;
    frame.repeats = repeats; frame.stepSize = step;
    frame.processed = false; frame.valid = true;
    sent.push_back({command,++next});
    return {true,next};
  }
};
struct ReferenceEvents : ShadeEvents {
  void onChanged(uint16_t) override {}
  void onCommand(somfy_commands,const char *,uint32_t) override {}
  void onSaveWanted() override {}
  void onSensorFlags() override {}
};
struct Rig {
  ShadeSettings settings;
  RemoteSettings remote;
  somfy_frame_t frame;
  ReferenceLink link{frame};
  ReferenceEvents events;
  uint8_t id = 7;
  const char name[21] = "Reference shutter";
  ShadeBehaviour b{settings,remote,frame,link,events,id,name};
  uint32_t now = 1000;
  Rig() {
    remote.bitLength = 56;
    settings.upTime = 20000; settings.downTime = 10000;
    settings.calibration.kind = LiftKind::segmented;
    settings.calibration.down = {1000,3000,1000,200};
    settings.calibration.up = {2000,10000,2000,500};
    b.restore(0,0,70,-1);
  }
  void run(uint32_t milliseconds) {
    while(milliseconds) {
      const auto step = std::min(10u,milliseconds);
      now += step; milliseconds -= step; b.tick(now);
    }
  }
  void event(tx_event_t type, uint32_t ticket) {
    somfy_tx_event_t e; e.type = type; e.ticket = ticket; e.at = now;
    b.onTxEvent(e);
  }
  void press(uint32_t ticket) {
    event(tx_event_t::started,ticket); run(274); event(tx_event_t::finished,ticket);
  }
  uint32_t start(float target) {
    const auto at = now;
    TEST_ASSERT_TRUE(b.moveToTarget(target,-1,now));
    TEST_ASSERT_FALSE(link.sent.empty());
    press(link.sent.back().ticket);
    return at;
  }
  void until(uint32_t at) { TEST_ASSERT_TRUE(at >= now); run(at - now); }
  void stopAt(uint32_t elapsed) {
    const auto at = start(100); until(at + elapsed);
    const auto before = link.sent.size();
    TEST_ASSERT_TRUE(b.sendCommand(somfy_commands::My,1,0,now));
    TEST_ASSERT_EQUAL_UINT(before + 1,link.sent.size());
    TEST_ASSERT_EQUAL_UINT8(uint8_t(somfy_commands::My),uint8_t(link.sent.back().command));
    press(link.sent.back().ticket);
  }
  void refuseInterior() {
    const auto before = link.sent.size();
    TEST_ASSERT_FALSE(b.moveToTarget(50,-1,now));
    TEST_ASSERT_FALSE(b.moveToGroupTarget(50,now));
    TEST_ASSERT_EQUAL_UINT(before,link.sent.size());
  }
};
void setUp() {}
void tearDown() {}

static void stopping_during_takeup_requires_reference_before_any_interior_rf() {
  Rig r; r.stopAt(700);
  TEST_ASSERT_FLOAT_WITHIN(0.01f,0,r.b.state().currentPos);
  r.refuseInterior();
}
static void stopping_during_endpoint_settling_requires_reference_before_interior_rf() {
  Rig r; r.stopAt(9500);
  TEST_ASSERT_FLOAT_WITHIN(0.01f,100,r.b.state().currentPos);
  r.refuseInterior();
}
static void numeric_position_correction_cannot_impersonate_human_endpoint_confirmation() {
  Rig r; r.stopAt(700);
  r.b.setPosition(0,-1);
  r.refuseInterior();
  const auto before = r.link.sent.size();
  confirm(r.b,false);
  TEST_ASSERT_EQUAL_UINT(before,r.link.sent.size());
  TEST_ASSERT_FLOAT_WITHIN(0.01f,0,outward(r.b,r.now));
  TEST_ASSERT_TRUE(r.b.moveToTarget(50,-1,r.now));
  TEST_ASSERT_EQUAL_UINT(before + 1,r.link.sent.size());
  TEST_ASSERT_EQUAL_UINT8(uint8_t(somfy_commands::Down),uint8_t(r.link.sent.back().command));
}
static void full_endpoint_run_recovers_without_recalibration() {
  for(unsigned path = 0; path < 5; ++path) {
    for(float origin : {0.0f,50.0f,100.0f}) for(float target : {0.0f,100.0f}) {
      Rig r; restoreReference(r.b,origin,true);
      const auto profile = r.settings.calibration;
      const auto duration = target == 0 ? r.settings.upTime : r.settings.downTime;
      uint32_t ticket = 81;
      if(path == 0) TEST_ASSERT_TRUE(r.b.moveToTarget(target,-1,r.now));
      else if(path == 1) TEST_ASSERT_TRUE(r.b.moveToGroupTarget(target,r.now));
      else if(path == 2) r.b.adoptGroupTarget(target,ticket,r.now);
      else if(path == 3) TEST_ASSERT_TRUE(r.b.sendCommand(target == 0 ? somfy_commands::Up : somfy_commands::Down,1,0,r.now));
      else {
        r.b.onGroupCommand(target == 0 ? somfy_commands::Up : somfy_commands::Down,1,r.now);
        r.b.onTxQueued(ticket,r.now);
        r.b.observeGroupStart(ticket,r.now);
      }
      if(path != 2 && path != 4) ticket = r.link.sent.back().ticket;
      r.run(3000); // Time in the radio queue is not travel time.
      TEST_ASSERT_TRUE(r.b.state().referenceRequired);
      const auto at = r.now; r.press(ticket);
      r.until(at + duration - 10);
      TEST_ASSERT_TRUE(r.b.state().referenceRequired);
      r.refuseInterior();
      r.until(at + duration);
      TEST_ASSERT_FALSE(r.b.state().referenceRequired);
      TEST_ASSERT_FALSE(r.b.state().endpointConfirmed); // Still a timed estimate.
      TEST_ASSERT_TRUE(r.b.isIdle());
      TEST_ASSERT_FLOAT_WITHIN(0.01f,target,outward(r.b,r.now));
      TEST_ASSERT_TRUE(sameLiftCalibration(profile,r.settings.calibration));
      TEST_ASSERT_EQUAL_UINT32(20000,r.settings.upTime);
      TEST_ASSERT_EQUAL_UINT32(10000,r.settings.downTime);
      TEST_ASSERT_EQUAL_UINT(path == 2 || path == 4 ? 0 : 1,r.link.sent.size());
      TEST_ASSERT_TRUE(r.b.moveToTarget(50,-1,r.now));
    }
  }
}
static void same_endpoint_repeat_preserves_recovery_clock_and_single_press() {
  Rig r; restoreReference(r.b,100,true);
  const auto at = r.start(100);
  r.until(at + 4000);
  TEST_ASSERT_TRUE(r.b.moveToTarget(100,-1,r.now));
  TEST_ASSERT_TRUE(r.b.moveToGroupTarget(100,r.now));
  TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size());
  r.until(at + 10000);
  TEST_ASSERT_FALSE(r.b.state().referenceRequired);
}
static void incomplete_press_and_stale_outcomes_cannot_recover_by_waiting() {
  for(unsigned fault = 0; fault < 5; ++fault) {
    Rig r; restoreReference(r.b,100,true);
    TEST_ASSERT_TRUE(r.b.moveToTarget(100,-1,r.now));
    const auto ticket = r.link.sent.back().ticket;
    if(fault == 0) r.event(tx_event_t::dropped,ticket);
    if(fault == 1) { r.event(tx_event_t::started,ticket); r.run(100); r.event(tx_event_t::aborted,ticket); }
    if(fault == 2) r.event(tx_event_t::started,ticket); // No complete press.
    if(fault == 3) r.event(tx_event_t::finished,ticket); // Missing actual start.
    if(fault == 4) r.press(ticket + 1); // Another job's successful press.
    r.run(60000);
    TEST_ASSERT_TRUE(r.b.state().referenceRequired);
    TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size());
    r.refuseInterior();
  }
}
static void recovery_is_cancelled_by_stop_override_numeric_correction_or_restart() {
  for(unsigned interruption = 0; interruption < 5; ++interruption) {
    Rig r; restoreReference(r.b,100,true);
    r.start(100); r.run(4000);
    if(interruption == 0) TEST_ASSERT_TRUE(r.b.stopGroupTarget(r.now));
    if(interruption == 1) r.b.onGroupCommand(somfy_commands::My,1,r.now);
    if(interruption == 2) {
      somfy_frame_t f{}; f.cmd = somfy_commands::Stop; f.valid = true; f.bitLength = 56;
      r.b.onFrame(f,false,r.now);
    }
    if(interruption == 3) r.b.setPosition(100,-1);
    if(interruption == 4) restoreReference(r.b,100,true);
    const auto sent = r.link.sent.size();
    r.run(60000);
    TEST_ASSERT_TRUE(r.b.state().referenceRequired);
    TEST_ASSERT_EQUAL_UINT(sent,r.link.sent.size());
  }
}
static void shared_group_press_recovers_each_member_on_its_own_saved_clock() {
  Rig fast, slow;
  slow.settings.downTime = 20000;
  restoreReference(fast.b,100,true); restoreReference(slow.b,100,true);
  fast.b.adoptGroupTarget(100,81,fast.now); slow.b.adoptGroupTarget(100,81,slow.now);
  fast.press(81); slow.press(81);
  fast.until(11000); slow.until(11000);
  TEST_ASSERT_FALSE(fast.b.state().referenceRequired);
  TEST_ASSERT_TRUE(slow.b.state().referenceRequired);
  slow.until(21000);
  TEST_ASSERT_FALSE(slow.b.state().referenceRequired);
  TEST_ASSERT_TRUE(fast.link.sent.empty()); TEST_ASSERT_TRUE(slow.link.sent.empty());
}
static void recovered_reference_survives_restore_and_millisecond_wrap() {
  Rig r; r.now = UINT32_MAX - 5000; restoreReference(r.b,100,true);
  r.start(100); r.run(10000 - 274);
  TEST_ASSERT_FALSE(r.b.state().referenceRequired);
  Rig restored; restoreReference(restored.b,r.b.state().currentPos,r.b.state().referenceRequired);
  TEST_ASSERT_FALSE(restored.b.state().referenceRequired);
  TEST_ASSERT_TRUE(restored.b.moveToTarget(50,-1,restored.now));
}
static void restored_reference_barrier_survives_numeric_correction_until_explicit_anchor() {
  Rig r; restoreReference(r.b,100,true);
  r.refuseInterior();
  TEST_ASSERT_FLOAT_WITHIN(0.01f,99,outward(r.b,r.now));
  r.b.setPosition(0,-1); r.refuseInterior();
  TEST_ASSERT_FLOAT_WITHIN(0.01f,1,outward(r.b,r.now));
  confirm(r.b,false);
  TEST_ASSERT_TRUE(r.b.moveToTarget(50,-1,r.now));
  Rig known; restoreReference(known.b,100,false);
  TEST_ASSERT_TRUE(known.b.moveToTarget(50,-1,known.now));
}
static void outward_endpoints_wait_for_completion_while_internal_visible_position_and_target_remain_exact() {
  for(bool up : {false,true}) {
    Rig r;
    if(up) r.b.restore(100,0,70,-1);
    const float origin = up ? 100 : 0, target = up ? 0 : 100;
    const auto at = r.start(target);
    r.until(at + (up ? 1000 : 700));
    TEST_ASSERT_FLOAT_WITHIN(0.01f,origin,r.b.state().currentPos);
    TEST_ASSERT_FLOAT_WITHIN(0.01f,up ? 99 : 1,outward(r.b,r.now));
    TEST_ASSERT_FLOAT_WITHIN(0.01f,target,r.b.state().target);
    r.until(at + (up ? 7000 : 2500));
    TEST_ASSERT_FLOAT_WITHIN(0.05f,up ? 75 : 25,r.b.state().currentPos);
    TEST_ASSERT_FLOAT_WITHIN(0.05f,r.b.state().currentPos,outward(r.b,r.now));
    r.until(at + (up ? 19000 : 9500));
    TEST_ASSERT_FLOAT_WITHIN(0.01f,target,r.b.state().currentPos);
    TEST_ASSERT_FLOAT_WITHIN(0.01f,up ? 1 : 99,outward(r.b,r.now));
    r.until(at + (up ? 20000 : 10000));
    TEST_ASSERT_FLOAT_WITHIN(0.01f,target,outward(r.b,r.now));
  }
}
static void dropped_or_partial_start_and_partial_stop_require_reference_without_another_my() {
  for(unsigned fault = 0; fault < 3; ++fault) {
    Rig r;
    TEST_ASSERT_TRUE(r.b.moveToTarget(100,-1,r.now));
    const auto start = r.link.sent.back().ticket;
    if(fault == 0) r.event(tx_event_t::dropped,start);
    else if(fault == 1) {
      r.event(tx_event_t::started,start); r.run(100); r.event(tx_event_t::aborted,start);
    } else {
      r.press(start); r.run(426); // 700ms after actual start, still taking up.
      TEST_ASSERT_TRUE(r.b.sendCommand(somfy_commands::My,1,0,r.now));
      const auto stop = r.link.sent.back().ticket;
      r.event(tx_event_t::started,stop); r.run(100); r.event(tx_event_t::aborted,stop);
    }
    const auto before = r.link.sent.size();
    r.run(25000);
    TEST_ASSERT_EQUAL_UINT(before,r.link.sent.size());
    r.refuseInterior();
  }
}
// A physical remote and a native group frame bypass the controller's owned
// Stop ticket. They still stop during an unknown flat mechanical phase.
static void received_stop_requires_reference(bool grouped, uint32_t elapsed) {
  for(auto command : {somfy_commands::My,somfy_commands::Stop}) {
    Rig r; const auto at = r.start(100); r.until(at + elapsed);
    const auto sentBefore = r.link.sent.size();
    if(grouped) r.b.onGroupCommand(command,1,r.now);
    else {
      somfy_frame_t frame{};
      frame.cmd = command; frame.remoteAddress = 123;
      frame.bitLength = 56; frame.valid = true;
      r.b.onFrame(frame,false,r.now);
    }
    r.run(10);
    TEST_ASSERT_EQUAL_UINT(sentBefore,r.link.sent.size());
    r.refuseInterior();
    confirm(r.b,false);
    TEST_ASSERT_TRUE(r.b.moveToTarget(50,-1,r.now));
  }
}
static void external_remote_stop_during_takeup_requires_reference() { received_stop_requires_reference(false,700); }
static void external_remote_stop_during_settling_requires_reference() { received_stop_requires_reference(false,9500); }
static void native_group_stop_during_takeup_requires_reference() { received_stop_requires_reference(true,700); }
static void native_group_stop_during_settling_requires_reference() { received_stop_requires_reference(true,9500); }
int main() {
  UNITY_BEGIN();
  RUN_TEST(external_remote_stop_during_takeup_requires_reference);
  RUN_TEST(external_remote_stop_during_settling_requires_reference);
  RUN_TEST(native_group_stop_during_takeup_requires_reference);
  RUN_TEST(native_group_stop_during_settling_requires_reference);
  RUN_TEST(stopping_during_takeup_requires_reference_before_any_interior_rf);
  RUN_TEST(stopping_during_endpoint_settling_requires_reference_before_interior_rf);
  RUN_TEST(numeric_position_correction_cannot_impersonate_human_endpoint_confirmation);
  RUN_TEST(full_endpoint_run_recovers_without_recalibration);
  RUN_TEST(same_endpoint_repeat_preserves_recovery_clock_and_single_press);
  RUN_TEST(incomplete_press_and_stale_outcomes_cannot_recover_by_waiting);
  RUN_TEST(recovery_is_cancelled_by_stop_override_numeric_correction_or_restart);
  RUN_TEST(shared_group_press_recovers_each_member_on_its_own_saved_clock);
  RUN_TEST(recovered_reference_survives_restore_and_millisecond_wrap);
  RUN_TEST(restored_reference_barrier_survives_numeric_correction_until_explicit_anchor);
  RUN_TEST(outward_endpoints_wait_for_completion_while_internal_visible_position_and_target_remain_exact);
  RUN_TEST(dropped_or_partial_start_and_partial_stop_require_reference_without_another_my);
  return UNITY_END();
}
