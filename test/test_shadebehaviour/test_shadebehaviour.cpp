#include <unity.h>
#include <vector>
#include "ShadeBehaviour.h"
#include "LocalControlPolicy.h"

// Scenario tests pinning what ShadeBehaviour does today, moved unchanged from
// SomfyShade.  Where the copies of a rule disagree the test says "today:" so
// a later reconcile shows up as a test change (the one left is #85).

#define ASSERT_POS(expected, actual) TEST_ASSERT_FLOAT_WITHIN(0.5f, (expected), (actual))
#define ASSERT_CMD(expected, actual) TEST_ASSERT_EQUAL_HEX8(static_cast<uint8_t>(expected), static_cast<uint8_t>(actual))

static const uint32_t ADDRESS = 0x123456;

// One command the shade sent through its MotorLink.
struct Sent {
  somfy_commands cmd;  // As it went on air, after flipCommands.
  uint8_t repeat;
  uint8_t stepSize;
  uint16_t delayMs;
  bool priority;
  uint32_t ticket;
};
// Builds the frame the way SomfyRemote::sendCommandAfter does and hands out
// tickets 1, 2, 3, ...  gpio sends without a ticket, refuseNext makes the
// radio refuse the next command.
struct FakeLink : MotorLink {
  somfy_frame_t &lastFrame;
  const RemoteSettings &remote;
  std::vector<Sent> sent;
  uint16_t rollingCode = 100;
  uint32_t nextTicket = 1;
  bool refuseNext = false;
  bool gpio = false;
  FakeLink(somfy_frame_t &lastFrame, const RemoteSettings &remote) : lastFrame(lastFrame), remote(remote) {}
  send_result_t send(somfy_commands cmd, uint8_t repeat, uint8_t stepSize, uint16_t delayMs, bool priority) override {
    send_result_t result;
    if(this->refuseNext) {
      this->refuseNext = false;
      return result;
    }
    somfy_frame_t frame = this->lastFrame;
    frame.rollingCode = this->rollingCode + 1;
    frame.remoteAddress = ADDRESS;
    frame.cmd = this->remote.flipCommands ? flipCommand(cmd) : cmd;
    frame.repeats = repeat;
    frame.bitLength = this->remote.bitLength;
    frame.stepSize = stepSize;
    frame.valid = true;
    frame.encKey = 0xA0 | static_cast<uint8_t>(frame.rollingCode & 0x000F);
    frame.processed = false;
    if(!this->gpio) {
      somfy_tx_job_t job;
      encodeTxJob(job, frame, repeat);
      result.ticket = this->nextTicket++;
    }
    result.sent = true;
    this->rollingCode = frame.rollingCode;
    this->lastFrame = frame;
    this->sent.push_back({frame.cmd, repeat, stepSize, delayMs, priority, result.ticket});
    return result;
  }
};
struct Command {
  somfy_commands cmd;
  std::string source;
};
struct FakeEvents : ShadeEvents {
  uint16_t changed = 0;
  std::vector<Command> commands;
  int saves = 0;
  int sensorFlags = 0;
  void onChanged(uint16_t bits) override { this->changed |= bits; }
  void onCommand(somfy_commands cmd, const char *source, uint32_t) override { this->commands.push_back({cmd, source}); }
  void onSaveWanted() override { this->saves++; }
  void onSensorFlags() override { this->sensorFlags++; }
};

// A shade with its settings, link and events, and a clock.
struct Rig {
  ShadeSettings settings;
  RemoteSettings remote;
  somfy_frame_t lastFrame;
  FakeLink link{lastFrame, remote};
  FakeEvents events;
  uint8_t id = 1;
  char name[21] = "Test";
  ShadeBehaviour b{settings, remote, lastFrame, link, events, id, name};
  uint32_t now = 1000;
  uint16_t remoteCode = 500;
  Rig() {
    this->remote.bitLength = 56;
    this->lastFrame.remoteAddress = ADDRESS;
  }
  const ShadeBehaviour::State &st() const { return this->b.state(); }
  // loop() passes for ms, 10 ms apart.
  void run(uint32_t ms) {
    for(uint32_t t = 0; t < ms; t += 10) {
      this->now += 10;
      this->b.tick(this->now);
    }
  }
  void event(tx_event_t type, uint32_t ticket) {
    somfy_tx_event_t evt;
    evt.type = type;
    evt.ticket = ticket;
    evt.at = this->now;
    this->b.onTxEvent(evt);
  }
  // The radio starts the last job sent.
  void onAir() { this->event(tx_event_t::started, this->lastSent().ticket); }
  const Sent &lastSent() const { return this->link.sent.back(); }
  // A remote press: the first frame, then repeats more of the same frame.
  void press(somfy_commands cmd, uint8_t repeats = 0, uint32_t address = ADDRESS, uint8_t stepSize = 0) {
    somfy_frame_t frame;
    frame.valid = true;
    frame.cmd = cmd;
    frame.stepSize = stepSize;
    frame.remoteAddress = address;
    frame.rollingCode = ++this->remoteCode;
    this->b.onFrame(frame, false, this->now);
    for(uint8_t i = 0; i < repeats; i++) {
      this->now += 30;
      this->b.onFrame(frame, false, this->now);
    }
  }
  // Receive passes with no frame, as loop() calls onWaitingFrame.
  void wait(uint32_t ms) {
    for(uint32_t t = 0; t < ms; t += 10) {
      this->now += 10;
      this->b.onWaitingFrame(this->now);
      this->b.tick(this->now);
    }
  }
  void sensorFrame(bool sunny, bool windy) {
    somfy_frame_t frame;
    frame.valid = true;
    frame.cmd = somfy_commands::Sensor;
    frame.remoteAddress = ADDRESS;
    // The sensor's bits ride in the rolling code, shifted down by four.
    frame.rollingCode = (sunny ? 0x02 : 0) | (windy ? 0x01 : 0);
    this->b.onFrame(frame, false, this->now);
  }
};

void setUp() {}
void tearDown() {}

/*********************************************************************
 * Commands from the web, MQTT and Home Assistant
 ********************************************************************/
static void test_down_waits_for_the_radio_then_travels() {
  Rig r;
  TEST_ASSERT_TRUE(r.b.sendCommand(somfy_commands::Down, 1, 0, r.now));
  ASSERT_CMD(somfy_commands::Down, r.lastSent().cmd);
  ASSERT_POS(100, r.st().target);
  r.run(2000);
  // The motor hasn't started until the command is on air.
  ASSERT_POS(0, r.st().currentPos);
  TEST_ASSERT_EQUAL_INT8(1, r.st().direction);
  r.onAir();
  r.run(5000);
  ASSERT_POS(50, r.st().currentPos);
  r.run(5100);
  ASSERT_POS(100, r.st().currentPos);
  TEST_ASSERT_EQUAL_INT8(0, r.st().direction);
  TEST_ASSERT_TRUE(r.events.saves > 0);
  TEST_ASSERT_TRUE(r.events.changed & SHADE_CHANGED_POSITION);
  // A run to the end limit sends no stop.
  TEST_ASSERT_EQUAL(1, r.link.sent.size());
}
static void test_refused_command_moves_nothing() {
  Rig r;
  r.link.refuseNext = true;
  TEST_ASSERT_FALSE(r.b.sendCommand(somfy_commands::Down, 1, 0, r.now));
  ASSERT_POS(0, r.st().target);
  r.run(1000);
  TEST_ASSERT_EQUAL_INT8(0, r.st().direction);
  TEST_ASSERT_EQUAL(0, r.events.commands.size());
}
static void test_hold_times_out_without_a_radio_event() {
  Rig r;
  r.b.sendCommand(somfy_commands::Down, 1, 0, r.now);
  r.run(29000);
  ASSERT_POS(0, r.st().currentPos);
  r.run(2000);
  // After 30 s it moves anyway, timed from the end of the hold.
  TEST_ASSERT_TRUE(r.st().currentPos > 0);
}
static void test_gpio_command_moves_at_once() {
  Rig r;
  r.link.gpio = true;
  r.b.sendCommand(somfy_commands::Down, 1, 0, r.now);
  r.run(5000);
  ASSERT_POS(50, r.st().currentPos);
}
static void test_same_direction_again_stops_tracking() {
  Rig r;
  r.b.sendCommand(somfy_commands::Down, 1, 0, r.now);
  r.onAir();
  r.run(3000);
  TEST_ASSERT_TRUE(r.b.sendCommand(somfy_commands::Down, 1, 0, r.now));
  // The motor stops by itself when it gets the same direction again.
  ASSERT_POS(r.st().currentPos, r.st().target);
  r.run(1000);
  ASSERT_POS(30, r.st().currentPos);
  TEST_ASSERT_EQUAL_INT8(0, r.st().direction);
}
static void test_stop_from_the_web_works_through_the_echo() {
  Rig r;
  r.b.sendCommand(somfy_commands::Down, 1, 0, r.now);
  r.onAir();
  r.run(4000);
  // sendCommand only sends Stop; hearing its own frame is what stops the shade.
  r.b.sendCommand(somfy_commands::Stop, 1, 0, r.now);
  ASSERT_CMD(somfy_commands::Stop, r.lastSent().cmd);
  ASSERT_POS(40, r.st().target);
  ASSERT_CMD(somfy_commands::Stop, r.events.commands.back().cmd);
  TEST_ASSERT_EQUAL_STRING("internal", r.events.commands.back().source.c_str());
}
static void test_move_to_target_sends_a_stop_there() {
  Rig r;
  TEST_ASSERT_TRUE(r.b.moveToTarget(40, -1, r.now));
  ASSERT_CMD(somfy_commands::Down, r.lastSent().cmd);
  r.onAir();
  r.run(4100);
  ASSERT_POS(40, r.st().currentPos);
  TEST_ASSERT_EQUAL(2, r.link.sent.size());
  ASSERT_CMD(somfy_commands::My, r.lastSent().cmd);
  TEST_ASSERT_TRUE(r.lastSent().priority);
  r.event(tx_event_t::finished, r.lastSent().ticket);
  r.run(1000);
  ASSERT_POS(40, r.st().currentPos);
}
static void test_dropped_stop_runs_on_to_the_limit() {
  Rig r;
  r.b.moveToTarget(40, -1, r.now);
  r.onAir();
  r.run(4100);
  r.event(tx_event_t::dropped, r.lastSent().ticket);
  ASSERT_POS(100, r.st().target);
  r.run(7000);
  ASSERT_POS(100, r.st().currentPos);
}
static void test_refused_stop_runs_on_to_the_limit() {
  Rig r;
  r.b.moveToTarget(40, -1, r.now);
  r.onAir();
  r.run(3900);
  r.link.refuseNext = true;
  r.run(200);
  TEST_ASSERT_EQUAL(1, r.link.sent.size());
  ASSERT_POS(100, r.st().target);
}
static void test_a_step_after_move_to_target_sends_no_stop() {
  // The stop at the target ends the positioning, so a later step stops by
  // itself.  A stop sent then would be a My to a still motor: its favorite.
  Rig r;
  r.b.moveToTarget(40, -1, r.now);
  r.onAir();
  r.run(4100);
  r.event(tx_event_t::finished, r.lastSent().ticket);
  const size_t before = r.link.sent.size();
  r.b.sendCommand(somfy_commands::StepDown, 1, 1, r.now);
  r.onAir();
  r.run(2000);
  TEST_ASSERT_EQUAL(before + 1, r.link.sent.size());
  ASSERT_CMD(somfy_commands::StepDown, r.lastSent().cmd);
  TEST_ASSERT_EQUAL_INT8(0, r.st().direction);
}
static void test_a_group_step_after_move_to_target_sends_no_stop() {
  Rig r;
  r.b.moveToTarget(40, -1, r.now);
  r.onAir();
  r.run(4100);
  const size_t before = r.link.sent.size();
  r.b.onGroupCommand(somfy_commands::StepDown, 1, r.now);
  r.run(1000);
  ASSERT_POS(41, r.st().currentPos);
  TEST_ASSERT_EQUAL(before, r.link.sent.size());
}
static void test_lcd_repeated_toggle_cannot_emit_long_my() {
  using namespace LocalUi;
  Rig r;
  ControlDescriptor d;d.proto=radio_proto::RTS;d.paired=true;d.shadeType=shade_types::garage1;d.bitLength=56;
  shade_request_t request;
  const auto result=prepareControlRequest(ControlAction::toggle,d,1,-1,0,request,127);
  if(result==ControlResult::done)r.b.sendCommand(request.command,request.repeat,request.stepSize,r.now);
  TEST_ASSERT_EQUAL(int(ControlResult::unsupported),int(result));
  TEST_ASSERT_EQUAL(0,r.link.sent.size());
  TEST_ASSERT_EQUAL(int(ControlResult::done),int(prepareControlRequest(ControlAction::toggle,d,1,-1,0,request)));
  r.b.sendCommand(request.command,1,request.stepSize,r.now);
  ASSERT_CMD(somfy_commands::My,r.lastSent().cmd);
  TEST_ASSERT_EQUAL(1,r.lastSent().repeat);
  d.bitLength=r.remote.bitLength=80;
  TEST_ASSERT_EQUAL(int(ControlResult::done),int(prepareControlRequest(ControlAction::toggle,d,1,-1,0,request,127)));
  r.b.sendCommand(request.command,request.repeat,request.stepSize,r.now);
  ASSERT_CMD(somfy_commands::Toggle,r.lastSent().cmd);
  TEST_ASSERT_EQUAL(127,r.lastSent().repeat);
}
static void test_toggle_on_a_56_bit_shade_sends_my() {
  Rig r;
  r.b.sendCommand(somfy_commands::Toggle, 1, 0, r.now);
  ASSERT_CMD(somfy_commands::My, r.lastSent().cmd);
  r.remote.bitLength = 80;
  r.b.sendCommand(somfy_commands::Toggle, 1, 0, r.now);
  ASSERT_CMD(somfy_commands::Toggle, r.lastSent().cmd);
}
static void test_flipped_shade_sends_the_other_way() {
  Rig r;
  r.remote.flipCommands = true;
  r.b.sendCommand(somfy_commands::Up, 1, 0, r.now);
  // On air it is Down; the shade itself still heads for the top.
  ASSERT_CMD(somfy_commands::Down, r.lastSent().cmd);
  ASSERT_POS(0, r.st().target);
}

/*********************************************************************
 * Frames from remotes
 ********************************************************************/
static void test_remote_down_and_my_stop() {
  Rig r;
  r.press(somfy_commands::Down);
  ASSERT_POS(100, r.st().target);
  ASSERT_CMD(somfy_commands::Down, r.events.commands.back().cmd);
  TEST_ASSERT_EQUAL_STRING("remote", r.events.commands.back().source.c_str());
  // A remote's frame is already on air, so nothing is held.
  r.run(3000);
  ASSERT_POS(30, r.st().currentPos);
  r.press(somfy_commands::My);
  ASSERT_POS(30, r.st().target);
  r.run(100);
  TEST_ASSERT_EQUAL_INT8(0, r.st().direction);
  TEST_ASSERT_EQUAL(0, r.link.sent.size());
}
static void test_remote_my_when_idle_goes_to_the_favorite_after_half_a_second() {
  Rig r;
  r.b.restore(0, 0, 60, -1);
  r.press(somfy_commands::My);
  ASSERT_POS(0, r.st().target);
  r.wait(400);
  ASSERT_POS(0, r.st().target);
  r.wait(200);
  ASSERT_POS(60, r.st().target);
}
static void test_remote_my_waits_half_a_second_across_the_millis_wrap() {
  Rig r;
  r.b.restore(0, 0, 60, -1);
  r.now = 0xFFFFFFFF - 200;
  r.press(somfy_commands::My);
  // The deadline is past the wrap; it still waits for it.
  r.wait(300);
  ASSERT_POS(0, r.st().target);
  r.wait(300);
  ASSERT_POS(60, r.st().target);
}
static void test_remote_my_held_sets_the_favorite() {
  Rig r;
  r.b.restore(30, 0, 60, -1);
  r.press(somfy_commands::My, 35);
  r.wait(600);
  ASSERT_POS(30, r.st().myPos);
  ASSERT_POS(30, r.st().target);
  TEST_ASSERT_TRUE(r.events.saves > 0);
}
static void test_remote_held_up_on_a_tilt_motor_tilts() {
  Rig r;
  r.settings.shadeType = shade_types::blind;
  r.settings.tiltType = tilt_types::tiltmotor;
  r.b.restore(50, 50, -1, -1);
  r.press(somfy_commands::Up);
  r.wait(600);
  // A short press moves the lift.
  ASSERT_POS(0, r.st().target);
  ASSERT_POS(50, r.st().tiltTarget);

  Rig h;
  h.settings.shadeType = shade_types::blind;
  h.settings.tiltType = tilt_types::tiltmotor;
  h.b.restore(50, 50, -1, -1);
  h.press(somfy_commands::Up, 15);
  h.wait(600);
  // A long one moves the tilt.
  ASSERT_POS(50, h.st().target);
  ASSERT_POS(0, h.st().tiltTarget);
}
static void test_remote_step_uses_the_frames_step_size() {
  Rig r;
  r.b.restore(50, 0, -1, -1);
  // A frame without a step size is one step.
  r.press(somfy_commands::StepDown);
  ASSERT_POS(51, r.st().target);
  // What this shade last sent doesn't matter.
  r.lastFrame.stepSize = 7;
  r.press(somfy_commands::StepDown, 0, ADDRESS, 3);
  // Steps count from where the shade is, still 50.
  ASSERT_POS(53, r.st().target);
}
static void test_a_held_step_button_steps_once() {
  // The repeats of a held step button are the same frame, so it steps once,
  // by the frame's step size, and nothing more once the press is over.
  Rig r;
  r.b.restore(50, 0, -1, -1);
  r.press(somfy_commands::StepDown, 20, ADDRESS, 2);
  ASSERT_POS(52, r.st().target);
  r.wait(1000);
  ASSERT_POS(52, r.st().target);
  ASSERT_POS(52, r.st().currentPos);
  TEST_ASSERT_EQUAL(1, r.events.commands.size());
}
static void test_web_step_uses_the_step_size_sent() {
  Rig r;
  r.b.restore(50, 0, -1, -1);
  r.b.sendCommand(somfy_commands::StepDown, 1, 3, r.now);
  TEST_ASSERT_EQUAL_UINT8(3, r.lastSent().stepSize);
  ASSERT_POS(53, r.st().target);
}
static void test_wind_blocks_a_remote_down() {
  Rig r;
  r.settings.sunSensor = true;
  r.sensorFrame(false, true);
  TEST_ASSERT_EQUAL(1, r.events.sensorFlags);
  TEST_ASSERT_TRUE(r.events.changed & SHADE_CHANGED_WINDY);
  r.press(somfy_commands::Down);
  ASSERT_POS(0, r.st().target);
}
static void test_wind_retracts_the_shade() {
  Rig r;
  r.b.restore(80, 0, -1, -1);
  r.sensorFrame(false, true);
  r.run(2100);
  ASSERT_POS(0, r.st().target);
}
static void test_sun_flag_frame_turns_it_on_and_saves() {
  Rig r;
  r.press(somfy_commands::SunFlag);
  TEST_ASSERT_TRUE(r.st().stateFlags & static_cast<uint8_t>(somfy_flags_t::SunFlag));
  TEST_ASSERT_EQUAL(1, r.events.saves);
  TEST_ASSERT_EQUAL(1, r.events.sensorFlags);
  r.press(somfy_commands::Flag);
  TEST_ASSERT_FALSE(r.st().stateFlags & static_cast<uint8_t>(somfy_flags_t::SunFlag));
}

/*********************************************************************
 * Integrated tilt
 ********************************************************************/
static void integrated(Rig &r) {
  r.settings.shadeType = shade_types::blind;
  r.settings.tiltType = tilt_types::integrated;
  r.settings.tiltTime = 2000;
}
static void test_integrated_tilt_turns_the_slats_first() {
  Rig r;
  integrated(r);
  TEST_ASSERT_TRUE(r.b.moveToTarget(40, 100, r.now));
  r.onAir();
  r.run(1500);
  // Still turning the slats; the lift waits.
  ASSERT_POS(75, r.st().currentTiltPos);
  ASSERT_POS(0, r.st().currentPos);
  r.run(2500);
  ASSERT_POS(100, r.st().currentTiltPos);
  ASSERT_POS(20, r.st().currentPos);
  r.run(2100);
  ASSERT_POS(40, r.st().currentPos);
  ASSERT_CMD(somfy_commands::My, r.lastSent().cmd);
  // The radio drops the stop and the shade runs on to 100%.
  r.event(tx_event_t::dropped, r.lastSent().ticket);
  r.run(6100);
  ASSERT_POS(100, r.st().currentPos);
}
static void test_today_integrated_tilt_turns_back_after_a_lift_target() {
  // today: moveToTarget without a tilt leaves the tilt target where it was,
  // so after the stop the shade turns its slats back with an Up.
  Rig r;
  integrated(r);
  r.b.moveToTarget(40, -1, r.now);
  r.onAir();
  r.run(6100);
  TEST_ASSERT_EQUAL(3, r.link.sent.size());
  ASSERT_CMD(somfy_commands::My, r.link.sent[1].cmd);
  ASSERT_CMD(somfy_commands::Up, r.link.sent[2].cmd);
  ASSERT_POS(0, r.st().tiltTarget);
  r.onAir();
  r.run(2100);
  ASSERT_POS(0, r.st().currentTiltPos);
  ASSERT_POS(40, r.st().currentPos);
}

/*********************************************************************
 * Tilt-only shades: the lift stays all the way down
 ********************************************************************/
enum class Source { web, remote, group };
static const char *sourceName(Source src) {
  switch(src) {
    case Source::web: return "web";
    case Source::remote: return "remote";
    default: return "group";
  }
}
// A tilt-only shade whose favorite tilt is 30, and whose lift something has
// moved to 60.  moving starts the tilt turning first.
static void tiltOnly(Rig &r, bool moving) {
  r.settings.shadeType = shade_types::blind;
  r.settings.tiltType = tilt_types::tiltonly;
  r.b.restore(100, 50, -1, 30);
  if(moving) {
    r.b.onGroupCommand(somfy_commands::Down, 1, r.now);
    r.run(500);
  }
  r.b.setPosition(60, -1);
}
static void tiltOnlyCommand(Rig &r, Source src, somfy_commands cmd) {
  switch(src) {
    case Source::web:
      r.b.sendCommand(cmd, 1, 0, r.now);
      r.onAir();
      break;
    case Source::remote:
      r.press(cmd);
      // Past the wait that tells a short press from a long one.
      r.wait(600);
      break;
    case Source::group:
      r.b.onGroupCommand(cmd, 1, r.now);
      break;
  }
}
static void test_tilt_only_lift_stays_down_whatever_the_source() {
  const Source sources[] = {Source::web, Source::remote, Source::group};
  const somfy_commands cmds[] = {somfy_commands::Up, somfy_commands::Down, somfy_commands::My};
  for(Source src : sources) {
    for(somfy_commands cmd : cmds) {
      for(bool moving : {false, true}) {
        Rig r;
        tiltOnly(r, moving);
        tiltOnlyCommand(r, src, cmd);
        r.run(1000);
        char msg[64];
        snprintf(msg, sizeof(msg), "%s %s%s", sourceName(src), translateSomfyCommand(cmd).c_str(), moving ? " while moving" : "");
        TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.5f, 100, r.st().target, msg);
        TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.5f, 100, r.st().currentPos, msg);
        TEST_ASSERT_EQUAL_INT8_MESSAGE(0, r.st().direction, msg);
        // What the tilt does.
        if(cmd == somfy_commands::Up) TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.5f, 0, r.st().tiltTarget, msg);
        else if(cmd == somfy_commands::Down) TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.5f, 100, r.st().tiltTarget, msg);
        else if(!moving) TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.5f, 30, r.st().tiltTarget, msg);
      }
    }
  }
}

/*********************************************************************
 * Groups
 ********************************************************************/
static void test_group_down_and_step() {
  Rig r;
  r.b.onGroupCommand(somfy_commands::Down, 1, r.now);
  ASSERT_POS(100, r.st().target);
  // A group command sends nothing itself.
  TEST_ASSERT_EQUAL(0, r.link.sent.size());
  Rig s;
  s.b.restore(50, 0, -1, -1);
  s.b.onGroupCommand(somfy_commands::StepDown, 1, s.now);
  ASSERT_POS(51, s.st().target);
}
static void test_group_step_preserves_transmitted_size_for_member_estimates() {
  for(auto cmd : {somfy_commands::StepUp, somfy_commands::StepDown}) {
    for(uint8_t steps : {uint8_t(0), uint8_t(1), uint8_t(3), uint8_t(127)}) {
      for(auto tilt : {tilt_types::none, tilt_types::integrated, tilt_types::tiltonly}) {
        Rig group, member, individual;
        group.remote.bitLength=member.remote.bitLength=individual.remote.bitLength=80;
        member.settings.tiltType=individual.settings.tiltType=tilt;
        member.b.restore(50,50,-1,-1); individual.b.restore(50,50,-1,-1);
        TEST_ASSERT_TRUE(group.link.send(cmd,1,steps,0,false).sent);
        TEST_ASSERT_EQUAL(steps,group.lastSent().stepSize);
        individual.b.sendCommand(cmd,1,steps,individual.now);
        member.b.onGroupCommand(group.lastFrame.cmd,group.lastFrame.repeats,member.now,group.lastFrame.stepSize);
        ASSERT_POS(individual.st().target,member.st().target);
        ASSERT_POS(individual.st().tiltTarget,member.st().tiltTarget);
        TEST_ASSERT_EQUAL(0,member.link.sent.size()); // no second member RF frame
      }
    }
  }
}
static void test_group_sun_flag_needs_a_sensor() {
  Rig r;
  r.b.onGroupCommand(somfy_commands::SunFlag, 1, r.now);
  TEST_ASSERT_FALSE(r.st().stateFlags & static_cast<uint8_t>(somfy_flags_t::SunFlag));
  r.settings.sunSensor = true;
  r.b.onGroupCommand(somfy_commands::SunFlag, 1, r.now);
  TEST_ASSERT_TRUE(r.st().stateFlags & static_cast<uint8_t>(somfy_flags_t::SunFlag));
  TEST_ASSERT_EQUAL(1, r.events.saves);
  // As for a frame, every group works its flags out again.
  TEST_ASSERT_EQUAL(1, r.events.sensorFlags);
  r.b.onGroupCommand(somfy_commands::Flag, 1, r.now);
  TEST_ASSERT_FALSE(r.st().stateFlags & static_cast<uint8_t>(somfy_flags_t::SunFlag));
  TEST_ASSERT_EQUAL(2, r.events.sensorFlags);
}

/*********************************************************************
 * The favorite
 ********************************************************************/
// The LCD's programming stage must never start a positioning sequence.
static void favorite_observation_revision_catches_fractional_changes_and_return_to_same_position() {
  Rig r;r.b.restore(30,0,70,-1);const auto before=r.b.favouriteObservationRevision();
  r.b.setPosition(30.1f,-1);const auto away=r.b.favouriteObservationRevision();TEST_ASSERT_TRUE(away>before);
  r.b.setPosition(30,-1);TEST_ASSERT_TRUE(r.b.favouriteObservationRevision()>away);
  const auto same=r.b.favouriteObservationRevision();r.b.setPosition(30,-1);TEST_ASSERT_EQUAL(same,r.b.favouriteObservationRevision());
  r.press(somfy_commands::My);TEST_ASSERT_TRUE(r.b.favouriteObservationRevision()>same);
}
static void test_explicit_favorite_set_and_clear_never_implicitly_move() {
  Rig r;r.b.restore(30,0,70,-1);
  TEST_ASSERT_TRUE(r.b.programMyPositionHere(false,r.now));
  TEST_ASSERT_EQUAL(1,r.link.sent.size());ASSERT_CMD(somfy_commands::My,r.lastSent().cmd);
  TEST_ASSERT_EQUAL(35,r.lastSent().repeat);TEST_ASSERT_EQUAL(0,r.lastSent().delayMs);
  TEST_ASSERT_EQUAL_FLOAT(30,r.st().target);TEST_ASSERT_EQUAL_FLOAT(30,r.st().myPos);
  TEST_ASSERT_FALSE(r.b.programMyPositionHere(true,r.now)); // First transmission unresolved.
  const int saves=r.events.saves;r.event(tx_event_t::finished,r.lastSent().ticket);
  TEST_ASSERT_EQUAL(saves+1,r.events.saves);
  TEST_ASSERT_TRUE(r.b.programMyPositionHere(false,r.now)); // Set is not toggle/clear.
  TEST_ASSERT_EQUAL(1,r.link.sent.size());
  TEST_ASSERT_TRUE(r.b.programMyPositionHere(true,r.now));
  TEST_ASSERT_EQUAL(2,r.link.sent.size());TEST_ASSERT_EQUAL(35,r.lastSent().repeat);
  TEST_ASSERT_EQUAL_FLOAT(-1,r.st().myPos);TEST_ASSERT_EQUAL_FLOAT(30,r.st().target);
  r.event(tx_event_t::dropped,r.lastSent().ticket);TEST_ASSERT_EQUAL_FLOAT(30,r.st().myPos);
  TEST_ASSERT_EQUAL(saves+1,r.events.saves);
}
static void test_explicit_favorite_clear_elsewhere_refuses_without_move_or_program() {
  Rig r;r.b.restore(30,0,70,-1);
  TEST_ASSERT_FALSE(r.b.programMyPositionHere(true,r.now));
  TEST_ASSERT_EQUAL(0,r.link.sent.size());TEST_ASSERT_EQUAL_FLOAT(30,r.st().target);
  TEST_ASSERT_EQUAL_FLOAT(70,r.st().myPos);
  r.b.moveToTarget(40,-1,r.now);const auto sent=r.link.sent.size();
  TEST_ASSERT_FALSE(r.b.programMyPositionHere(false,r.now));TEST_ASSERT_EQUAL(sent,r.link.sent.size());
}
static void test_explicit_favorite_tilt_uses_exact_observed_positions() {
  for(auto tilt:{tilt_types::integrated,tilt_types::tiltmotor,tilt_types::euromode,tilt_types::tiltonly}) {
    Rig r;r.settings.tiltType=tilt;r.b.restore(100,42,70,70);r.b.setPosition(100,42.5f);
    TEST_ASSERT_TRUE(r.b.programMyPositionHere(false,r.now));
    TEST_ASSERT_EQUAL_FLOAT(42.5f,r.st().myTiltPos);
    TEST_ASSERT_EQUAL_FLOAT(tilt==tilt_types::tiltonly?-1:100,r.st().myPos);
    r.event(tx_event_t::finished,r.lastSent().ticket);
    r.b.setPosition(100,42.6f);TEST_ASSERT_FALSE(r.b.programMyPositionHere(true,r.now));
    TEST_ASSERT_EQUAL(1,r.link.sent.size());
    r.b.setPosition(100,42.5f);TEST_ASSERT_TRUE(r.b.programMyPositionHere(true,r.now));
    TEST_ASSERT_EQUAL_FLOAT(-1,r.st().myPos);TEST_ASSERT_EQUAL_FLOAT(-1,r.st().myTiltPos);
    TEST_ASSERT_EQUAL(2,r.link.sent.size());
  }
}
static void test_explicit_favorite_rejects_toggle_and_drycontact_commands() {
  for(auto type:{shade_types::garage1,shade_types::lgate1,shade_types::cgate1,shade_types::rgate1,shade_types::drycontact,shade_types::drycontact2}) {
    Rig r;r.settings.shadeType=type;r.b.restore(30,0,70,-1);
    TEST_ASSERT_FALSE(r.b.programMyPositionHere(false,r.now));
    TEST_ASSERT_FALSE(r.b.programMyPositionHere(true,r.now));
    TEST_ASSERT_EQUAL(0,r.link.sent.size());TEST_ASSERT_EQUAL_FLOAT(30,r.st().target);
  }
}
static void test_explicit_favorite_refused_program_restores_previous_values() {
  Rig r;r.b.restore(30,0,70,-1);r.link.refuseNext=true;
  TEST_ASSERT_FALSE(r.b.programMyPositionHere(false,r.now));
  TEST_ASSERT_EQUAL_FLOAT(70,r.st().myPos);TEST_ASSERT_EQUAL(0,r.link.sent.size());
  TEST_ASSERT_EQUAL(0,r.events.saves);
}
static void test_set_favorite_here_is_committed_when_all_on_air() {
  Rig r;
  r.b.restore(30, 0, -1, -1);
  TEST_ASSERT_TRUE(r.b.setMyPosition(30, -1, r.now));
  ASSERT_CMD(somfy_commands::My, r.lastSent().cmd);
  TEST_ASSERT_EQUAL_UINT8(35, r.lastSent().repeat);
  ASSERT_POS(30, r.st().myPos);
  const int saves = r.events.saves;
  r.event(tx_event_t::finished, r.lastSent().ticket);
  TEST_ASSERT_EQUAL(saves + 1, r.events.saves);
}
static void test_set_favorite_dropped_keeps_the_old_one() {
  Rig r;
  r.b.restore(30, 0, 70, -1);
  r.b.setMyPosition(30, -1, r.now);
  r.event(tx_event_t::dropped, r.lastSent().ticket);
  ASSERT_POS(70, r.st().myPos);
}
static void test_set_favorite_elsewhere_moves_there_first() {
  Rig r;
  TEST_ASSERT_TRUE(r.b.setMyPosition(40, -1, r.now));
  ASSERT_CMD(somfy_commands::Down, r.lastSent().cmd);
  r.onAir();
  r.run(4100);
  // The stop, then the long My 200 ms later that stores it.
  ASSERT_POS(40, r.st().myPos);
  ASSERT_CMD(somfy_commands::My, r.lastSent().cmd);
  TEST_ASSERT_EQUAL_UINT8(35, r.lastSent().repeat);
  TEST_ASSERT_EQUAL_UINT16(200, r.lastSent().delayMs);
}
static void test_sim_my_favorite_moves_to_it() {
  Rig r;
  r.settings.simMy = true;
  r.b.restore(0, 0, 60, -1);
  TEST_ASSERT_TRUE(r.b.moveToMyPosition(r.now));
  ASSERT_CMD(somfy_commands::Down, r.lastSent().cmd);
  ASSERT_POS(60, r.st().target);
}

/*********************************************************************
 * Dry contacts and one-button devices
 ********************************************************************/
static void test_garage_my_toggles_open_and_shut() {
  Rig r;
  r.settings.shadeType = shade_types::garage1;
  r.press(somfy_commands::My);
  ASSERT_POS(100, r.st().target);
  r.run(10100);
  r.press(somfy_commands::My);
  ASSERT_POS(0, r.st().target);
}

/*********************************************************************
 * Time, setup and the outside writers
 ********************************************************************/
static void test_travel_across_the_millis_wrap() {
  Rig r;
  r.now = 0xFFFFFFFF - 2000;
  r.press(somfy_commands::Down);
  r.run(5000);
  ASSERT_POS(50, r.st().currentPos);
}
static void test_restore_set_position_and_clear_tilt() {
  Rig r;
  r.b.restore(42.6f, 10.2f, 30, 5);
  ASSERT_POS(42.6f, r.st().currentPos);
  // The targets are the whole positions.
  TEST_ASSERT_EQUAL_FLOAT(42.0f, r.st().target);
  TEST_ASSERT_EQUAL_FLOAT(10.0f, r.st().tiltTarget);
  TEST_ASSERT_EQUAL_UINT16(0, r.events.changed);
  r.b.setPosition(70, -1);
  ASSERT_POS(70, r.st().currentPos);
  ASSERT_POS(70, r.st().target);
  ASSERT_POS(10.2f, r.st().currentTiltPos);
  TEST_ASSERT_TRUE(r.events.changed & SHADE_CHANGED_POSITION);
  r.b.clearTilt();
  TEST_ASSERT_EQUAL_FLOAT(0.0f, r.st().currentTiltPos);
  TEST_ASSERT_EQUAL_FLOAT(-1.0f, r.st().myTiltPos);
}

static void test_administration_idle_rejects_a_held_frame_without_side_effects() {
  Rig r;TEST_ASSERT_TRUE(r.b.idleForAdministration());
  r.press(somfy_commands::My);
  TEST_ASSERT_TRUE(r.b.isIdle());
  const auto sent=r.link.sent.size();const auto saves=r.events.saves;
  TEST_ASSERT_FALSE(r.b.idleForAdministration());
  TEST_ASSERT_EQUAL(sent,r.link.sent.size());TEST_ASSERT_EQUAL(saves,r.events.saves);
  r.wait(600);TEST_ASSERT_TRUE(r.b.idleForAdministration());
}
static void test_administration_idle_rejects_a_queued_hold_until_resolved() {
  Rig r;r.b.onTxQueued(99,r.now);TEST_ASSERT_TRUE(r.b.isIdle());
  TEST_ASSERT_FALSE(r.b.idleForAdministration());
  r.event(tx_event_t::dropped,99);TEST_ASSERT_TRUE(r.b.idleForAdministration());
}
static void test_administration_idle_waits_for_the_stop_outcome() {
  Rig r;TEST_ASSERT_TRUE(r.b.moveToTarget(40,-1,r.now));
  TEST_ASSERT_FALSE(r.b.idleForAdministration());r.onAir();r.run(4100);
  TEST_ASSERT_TRUE(r.b.isIdle());TEST_ASSERT_FALSE(r.b.idleForAdministration());
  r.event(tx_event_t::finished,r.lastSent().ticket);
  TEST_ASSERT_TRUE(r.b.idleForAdministration());
}
static void test_administration_idle_waits_for_favourite_programming() {
  Rig r;r.b.restore(30,0,-1,-1);
  TEST_ASSERT_TRUE(r.b.setMyPosition(30,-1,r.now));
  TEST_ASSERT_TRUE(r.b.isIdle());TEST_ASSERT_FALSE(r.b.idleForAdministration());
  r.event(tx_event_t::finished,r.lastSent().ticket);
  TEST_ASSERT_TRUE(r.b.idleForAdministration());
}
// A native group Favorite has already been transmitted on the group address.
// Displaced local sequences may not append member STOP or favourite programming.
static void test_group_favorite_displaces_position_simmy_and_programming_sequences() {
  for(unsigned source=0;source<4;++source) {
    Rig r;r.remote.bitLength=80;r.settings.tiltType=tilt_types::tiltmotor;
    r.b.restore(0,0,60,40);
    if(source==0) TEST_ASSERT_TRUE(r.b.moveToTarget(80,80,r.now));
    if(source==1) {r.settings.simMy=true;TEST_ASSERT_TRUE(r.b.moveToMyPosition(r.now));}
    if(source==2) TEST_ASSERT_TRUE(r.b.setMyPosition(80,80,r.now));
    if(source==3) TEST_ASSERT_TRUE(r.b.moveToTiltTarget(80,r.now));
    r.onAir();r.run(200);const auto sent=r.link.sent.size();
    r.b.onGroupCommand(somfy_commands::Favorite,3,r.now);
    r.run(30000);
    TEST_ASSERT_EQUAL(sent,r.link.sent.size());
    ASSERT_POS(60,r.st().currentPos);ASSERT_POS(40,r.st().currentTiltPos);
    ASSERT_POS(60,r.st().myPos);ASSERT_POS(40,r.st().myTiltPos);
    TEST_ASSERT_TRUE(r.b.idleForAdministration());
  }
}
static void test_group_favorite_consumes_obsolete_deferred_my_without_replay() {
  for(bool longPress:{false,true}) {
    Rig r;r.remote.bitLength=80;r.settings.simMy=true;r.b.restore(0,0,60,-1);
    r.press(somfy_commands::My);r.lastFrame.repeats=longPress?35:0;
    TEST_ASSERT_FALSE(r.lastFrame.processed);TEST_ASSERT_NOT_EQUAL(0,r.lastFrame.await);
    r.b.onGroupCommand(somfy_commands::Favorite,3,r.now);
    r.run(1000);r.wait(600);r.run(30000);r.wait(600);
    TEST_ASSERT_EQUAL(0,r.link.sent.size());ASSERT_POS(60,r.st().target);
    ASSERT_POS(60,r.st().myPos);TEST_ASSERT_TRUE(r.b.idleForAdministration());
  }
}
static void test_group_favorite_preserves_already_accepted_tx_outcomes() {
  // A queued position command remains unsettled until its real outcome arrives.
  Rig queued;queued.b.restore(0,0,60,-1);queued.b.moveToTarget(80,-1,queued.now);
  const auto moving=queued.lastSent().ticket;
  queued.b.onGroupCommand(somfy_commands::Favorite,3,queued.now);
  queued.run(1000);TEST_ASSERT_FALSE(queued.b.idleForAdministration());
  queued.event(tx_event_t::started,moving);queued.run(30000);
  TEST_ASSERT_EQUAL(1,queued.link.sent.size());ASSERT_POS(60,queued.st().myPos);
  TEST_ASSERT_TRUE(queued.b.idleForAdministration());
  // Already accepted programming still commits/restores from its actual ticket.
  for(bool finished:{false,true}) {
    Rig programming;programming.b.restore(30,0,70,-1);
    programming.b.setMyPosition(30,-1,programming.now);
    const auto ticket=programming.lastSent().ticket;
    programming.b.onGroupCommand(somfy_commands::Favorite,3,programming.now);
    programming.run(1000);TEST_ASSERT_FALSE(programming.b.idleForAdministration());
    programming.event(finished?tx_event_t::finished:tx_event_t::dropped,ticket);
    TEST_ASSERT_EQUAL(1,programming.link.sent.size());
    ASSERT_POS(finished?30:70,programming.st().myPos);
    TEST_ASSERT_TRUE(programming.b.idleForAdministration());
  }
}
static void test_group_target_waits_then_stops_each_member_at_own_time() {
  Rig fast, slow;
  fast.settings.downTime = 20000; slow.settings.downTime = 24000;
  fast.b.adoptGroupTarget(50, 81, fast.now);
  slow.b.adoptGroupTarget(50, 81, slow.now);
  fast.run(2000); slow.run(2000);
  ASSERT_POS(0, fast.st().currentPos); ASSERT_POS(0, slow.st().currentPos);
  fast.event(tx_event_t::started,81); fast.event(tx_event_t::finished,81); slow.event(tx_event_t::started,81); slow.event(tx_event_t::finished,81);
  fast.run(10000); slow.run(10000);
  ASSERT_POS(50, fast.st().currentPos); ASSERT_POS(41.67, slow.st().currentPos);
  TEST_ASSERT_EQUAL_UINT(1, fast.link.sent.size()); TEST_ASSERT_EQUAL_UINT(0,slow.link.sent.size());
  slow.run(2000); ASSERT_POS(50, slow.st().currentPos); TEST_ASSERT_EQUAL_UINT(1,slow.link.sent.size());
}
static void test_group_target_drop_cancels_without_stop() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::dropped,81); r.run(15000);
  ASSERT_POS(0,r.st().currentPos); ASSERT_POS(0,r.st().target); TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
}
static void test_group_command_cancels_old_target_stop() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(1000);
  r.b.onGroupCommand(somfy_commands::Down,1,r.now); r.run(12000);
  ASSERT_POS(100,r.st().currentPos); TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
}
static void test_group_stop_tracks_queue_delay_until_on_air() {
  Rig r; r.settings.downTime=10000;
  r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(5000);
  const auto stop=r.lastSent().ticket;
  r.run(200); ASSERT_POS(52,r.st().currentPos); TEST_ASSERT_EQUAL_INT8(1,r.st().direction);
  r.event(tx_event_t::started,stop); ASSERT_POS(52,r.st().currentPos); ASSERT_POS(52,r.st().target);
  TEST_ASSERT_TRUE(r.b.isIdle());
}
static void test_group_dropped_stop_does_not_report_target_completion() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(5000);
  r.event(tx_event_t::dropped,r.lastSent().ticket); ASSERT_POS(100,r.st().target);
  r.run(100); TEST_ASSERT_TRUE(r.st().currentPos>50); TEST_ASSERT_EQUAL_INT8(1,r.st().direction);
}
static void test_group_refused_automatic_stop_runs_to_limit() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(4900);
  r.link.refuseNext=true; r.run(100);
  ASSERT_POS(100,r.st().target); TEST_ASSERT_EQUAL_INT8(1,r.st().direction);
}
static void test_group_replacement_stops_before_new_target_and_waits_for_start() {
  Rig r; r.b.adoptGroupTarget(80,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(3000);
  TEST_ASSERT_TRUE(r.b.moveToGroupTarget(20,r.now));
  ASSERT_CMD(somfy_commands::My,r.lastSent().cmd); const auto stop=r.lastSent().ticket;
  r.run(100); ASSERT_POS(31,r.st().currentPos); TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size());
  r.event(tx_event_t::started,stop);
  ASSERT_CMD(somfy_commands::My,r.lastSent().cmd); TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size());
  r.event(tx_event_t::finished,stop);
  ASSERT_CMD(somfy_commands::Up,r.lastSent().cmd); ASSERT_POS(20,r.st().target);
  r.run(200); ASSERT_POS(31,r.st().currentPos);
  r.onAir(); r.run(1100); ASSERT_POS(20,r.st().currentPos);
}
static void test_group_refused_replacement_keeps_existing_target_stop() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(3000);
  r.link.refuseNext=true; TEST_ASSERT_FALSE(r.b.moveToGroupTarget(20,r.now));
  ASSERT_POS(50,r.st().target); r.run(2000); TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size());
  ASSERT_CMD(somfy_commands::My,r.lastSent().cmd);
}
static void test_group_pending_start_defers_stop_and_retains_latest_request() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now);
  // The later target replaces the earlier deferred stop: latest request wins.
  TEST_ASSERT_TRUE(r.b.hasPendingGroupStart()); TEST_ASSERT_TRUE(r.b.stopGroupTarget(r.now));
  TEST_ASSERT_TRUE(r.b.moveToGroupTarget(20,r.now)); TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
  r.event(tx_event_t::started,81); TEST_ASSERT_TRUE(r.b.hasPendingGroupStart());
  r.event(tx_event_t::finished,81); TEST_ASSERT_FALSE(r.b.hasPendingGroupStart());
  ASSERT_POS(20,r.st().target); TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
}
static void test_group_endpoint_pending_start_remains_guarded() {
  Rig r; r.b.adoptGroupTarget(0,81,r.now); r.run(1000);
  TEST_ASSERT_TRUE(r.b.hasPendingGroupStart()); TEST_ASSERT_TRUE(r.b.stopGroupTarget(r.now));
  r.event(tx_event_t::started,81); TEST_ASSERT_TRUE(r.b.hasPendingGroupStart());
  r.event(tx_event_t::finished,81); TEST_ASSERT_FALSE(r.b.hasPendingGroupStart());
  // Already at its endpoint: the deferred stop has nothing to stop, so no My.
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
}
static void test_group_pending_start_never_invents_motion_after_timeout() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.run(60000);
  ASSERT_POS(0,r.st().currentPos); TEST_ASSERT_FALSE(r.b.hasPendingGroupStart());
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
}
static void test_group_aborted_partial_stop_cancels_deferred_without_second_my() {
  Rig r; r.b.adoptGroupTarget(80,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(3000);
  TEST_ASSERT_TRUE(r.b.moveToGroupTarget(20,r.now)); const auto stop=r.lastSent().ticket;
  r.event(tx_event_t::started,stop); r.run(100);
  TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size()); TEST_ASSERT_TRUE(r.b.hasGroupTargetWork());
  r.event(tx_event_t::aborted,stop); ASSERT_POS(100,r.st().target); r.run(1000);
  TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size()); TEST_ASSERT_TRUE(r.st().currentPos>30);
}
static void test_group_flag_preserves_target_and_timed_stop() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(2000);
  r.b.onGroupCommand(somfy_commands::Flag,1,r.now); r.run(3000);
  TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size()); ASSERT_CMD(somfy_commands::My,r.lastSent().cmd);
}
static void test_group_stop_after_started_cancels_deferred_restart() {
  Rig r; r.b.adoptGroupTarget(80,81,r.now); r.event(tx_event_t::started,81); r.event(tx_event_t::finished,81); r.run(3000);
  TEST_ASSERT_TRUE(r.b.moveToGroupTarget(20,r.now)); const auto stop=r.lastSent().ticket;
  r.event(tx_event_t::started,stop); TEST_ASSERT_TRUE(r.b.stopGroupTarget(r.now));
  r.event(tx_event_t::finished,stop); TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size());
  TEST_ASSERT_FALSE(r.b.hasGroupTargetWork());
}
static void test_group_partial_start_cancels_timed_stop() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.event(tx_event_t::started,81); r.run(6000);
  r.event(tx_event_t::aborted,81); ASSERT_POS(100,r.st().target); r.run(10000);
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size()); TEST_ASSERT_FALSE(r.b.hasGroupTargetWork());
}
static void test_group_short_target_waits_for_complete_start_without_reversing_estimate() {
  Rig r; r.b.adoptGroupTarget(1,81,r.now); r.event(tx_event_t::started,81); r.run(200);
  ASSERT_POS(2,r.st().currentPos); TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
  // Accepted, but held back until the start has fully gone on air.
  TEST_ASSERT_TRUE(r.b.stopGroupTarget(r.now)); TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
  r.event(tx_event_t::finished,81); r.run(10);
  TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size()); ASSERT_CMD(somfy_commands::My,r.lastSent().cmd);
  TEST_ASSERT_EQUAL_INT8(1,r.st().direction); TEST_ASSERT_TRUE(r.st().currentPos>=2);
}
static void test_ordinary_group_start_coalesces_target_until_finished() {
  Rig r;
  r.b.onGroupCommand(somfy_commands::Down,1,r.now);
  r.b.onTxQueued(81,r.now);
  r.b.observeGroupStart(81,r.now);
  TEST_ASSERT_TRUE(r.b.hasPendingGroupStart());
  // Accepted without RF: no priority My may overtake the queued start.
  TEST_ASSERT_TRUE(r.b.moveToGroupTarget(20,r.now));
  r.event(tx_event_t::started,81); r.run(100);
  TEST_ASSERT_TRUE(r.b.hasPendingGroupStart());
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
  r.event(tx_event_t::finished,81);
  TEST_ASSERT_FALSE(r.b.hasPendingGroupStart());
  // Still ahead in the press's direction: only the stop deadline changes.
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size()); ASSERT_POS(20,r.st().target);
  r.run(20000);
  TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size()); ASSERT_CMD(somfy_commands::My,r.lastSent().cmd);
}
static void test_ordinary_group_start_defers_stop_until_finished() {
  Rig r;
  r.b.onGroupCommand(somfy_commands::Down,1,r.now);
  r.b.onTxQueued(81,r.now);
  r.b.observeGroupStart(81,r.now);
  TEST_ASSERT_TRUE(r.b.stopGroupTarget(r.now));
  r.event(tx_event_t::started,81); r.run(100);
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
  r.event(tx_event_t::finished,81);
  TEST_ASSERT_EQUAL_UINT(1,r.link.sent.size()); ASSERT_CMD(somfy_commands::My,r.lastSent().cmd);
}
static void test_dropped_ordinary_start_discards_deferred_stop() {
  Rig r;
  r.b.onGroupCommand(somfy_commands::Down,1,r.now);
  r.b.onTxQueued(81,r.now);
  r.b.observeGroupStart(81,r.now);
  TEST_ASSERT_TRUE(r.b.stopGroupTarget(r.now));
  r.event(tx_event_t::dropped,81); r.run(1000);
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size()); TEST_ASSERT_TRUE(r.b.groupPlanFailed());
}
static void test_pending_group_start_without_outcome_times_out() {
  Rig r; r.b.adoptGroupTarget(50,81,r.now); r.run(31000);
  TEST_ASSERT_FALSE(r.b.hasPendingGroupStart()); TEST_ASSERT_TRUE(r.b.groupPlanFailed());
  ASSERT_POS(0,r.st().currentPos); TEST_ASSERT_TRUE(r.b.isIdle());
  TEST_ASSERT_EQUAL_UINT(0,r.link.sent.size());
}
/*********************************************************************
 * Tilting shades: flipped remotes and favorites
 ********************************************************************/
static void flippedPress(tilt_types type, bool flip, bool down, bool held) {
  Rig r;
  r.settings.shadeType = shade_types::blind;
  r.settings.tiltType = type;
  r.remote.flipCommands = flip;
  r.b.restore(50, 50, -1, -1);
  r.press(down != flip ? somfy_commands::Down : somfy_commands::Up, held ? 25 : 0);
  r.wait(600);
  // A long press tilts a tilt motor and lifts in euromode, a short one the other.
  const bool tilt = held == (type == tilt_types::tiltmotor);
  ASSERT_POS(down ? 100 : 0, tilt ? r.st().tiltTarget : r.st().target);
  ASSERT_POS(50, tilt ? r.st().target : r.st().tiltTarget);
  TEST_ASSERT_EQUAL(0, r.link.sent.size());
}
static void test_flipped_remote_press_is_tracked_the_way_the_motor_moves() {
  for(auto type : {tilt_types::tiltmotor, tilt_types::euromode})
    for(bool flip : {false, true})
      for(bool down : {false, true})
        for(bool held : {false, true}) flippedPress(type, flip, down, held);
}
static void test_a_long_held_press_is_announced_once() {
  for(auto type : {tilt_types::tiltmotor, tilt_types::euromode}) {
    // Down also announces the press as it arrives, so count what waiting adds.
    Rig r;
    r.settings.shadeType = shade_types::blind;
    r.settings.tiltType = type;
    r.b.restore(50, 50, -1, -1);
    r.press(somfy_commands::Up, 25);
    const size_t before = r.events.commands.size();
    r.wait(600);
    TEST_ASSERT_EQUAL(before + 1, r.events.commands.size());
  }
}
static void test_asking_for_the_favorite_again_clears_it() {
  for(auto type : {tilt_types::tiltonly, tilt_types::tiltmotor, tilt_types::integrated}) {
    Rig r;
    r.settings.shadeType = shade_types::blind;
    r.settings.tiltType = type;
    const bool only = type == tilt_types::tiltonly;
    r.b.restore(only ? 100 : 40, 30, only ? -1 : 40, 30);
    TEST_ASSERT_TRUE(r.b.setMyPosition(only ? 100 : 40, 30, r.now));
    r.events.changed = 0;
    r.run(100);
    TEST_ASSERT_EQUAL_FLOAT(-1, r.st().myPos);
    TEST_ASSERT_EQUAL_FLOAT(-1, r.st().myTiltPos);
    // MQTT hears about it, and the motor got a short My and then the long one.
    TEST_ASSERT_EQUAL(!only, !!(r.events.changed & SHADE_CHANGED_MY_POS));
    TEST_ASSERT_TRUE(r.events.changed & SHADE_CHANGED_MY_TILT_POS);
    TEST_ASSERT_EQUAL(2, r.link.sent.size());
    ASSERT_CMD(somfy_commands::My, r.lastSent().cmd);
    TEST_ASSERT_EQUAL_UINT8(35, r.lastSent().repeat);
    // A long press that doesn't go out in full leaves the favorite as it was.
    r.event(tx_event_t::dropped, r.lastSent().ticket);
    TEST_ASSERT_EQUAL_FLOAT(30, r.st().myTiltPos);
  }
}
static void test_tilt_only_favorite_never_gets_a_lift() {
  Rig r;
  r.settings.shadeType = shade_types::blind;
  r.settings.tiltType = tilt_types::tiltonly;
  r.settings.tiltTime = 1000;
  r.b.restore(100, 30, -1, -1);
  TEST_ASSERT_TRUE(r.b.setMyPosition(100, 60, r.now));
  r.onAir();
  r.run(2000);
  TEST_ASSERT_EQUAL_FLOAT(-1, r.st().myPos);
  ASSERT_POS(60, r.st().myTiltPos);
}
static void test_a_new_command_drops_a_favorite_not_reached_yet() {
  Rig r;
  r.settings.simMy = true;
  r.b.restore(0, 0, 50, -1);
  TEST_ASSERT_TRUE(r.b.setMyPosition(50, -1, r.now)); // clears it once there
  r.onAir();
  r.run(1000);
  TEST_ASSERT_TRUE(r.b.moveToTarget(80, -1, r.now));
  r.onAir();
  r.run(12000);
  ASSERT_POS(80, r.st().currentPos);
  TEST_ASSERT_EQUAL_FLOAT(50, r.st().myPos);
  for(const auto &sent : r.link.sent) TEST_ASSERT_TRUE(sent.repeat < 35);
}
static void longMy(tilt_types type, float pos, float tilt, float myPos, float myTilt, float wantPos, float wantTilt) {
  Rig r;
  r.settings.shadeType = shade_types::blind;
  r.settings.tiltType = type;
  r.b.restore(pos, tilt, myPos, myTilt);
  r.press(somfy_commands::My, 40);
  r.wait(600);
  TEST_ASSERT_EQUAL_FLOAT(wantPos, r.st().myPos);
  TEST_ASSERT_EQUAL_FLOAT(wantTilt, r.st().myTiltPos);
}
static void test_long_my_on_the_remote_compares_the_tilt_too() {
  // Same lift, another tilt: a new favorite.
  longMy(tilt_types::integrated, 40, 70, 40, 30, 40, 70);
  longMy(tilt_types::integrated, 40, 30, 40, 30, -1, -1);
  longMy(tilt_types::integrated, 20, 30, 40, 30, 20, 30);
  // A favorite without a tilt is matched on its lift.
  longMy(tilt_types::integrated, 40, 70, 40, -1, -1, -1);
  longMy(tilt_types::tiltonly, 100, 30, -1, 30, -1, -1);
  longMy(tilt_types::tiltonly, 100, 70, -1, 30, -1, 70);
  longMy(tilt_types::none, 40, 0, 40, -1, -1, -1);
}
/*********************************************************************
 * Flipped positions
 ********************************************************************/
static void test_flipped_position_is_published_when_the_shown_number_changes() {
  Rig r;
  r.settings.shadeType = shade_types::blind;
  r.settings.tiltType = tilt_types::integrated;
  r.settings.flipPosition = true;
  r.b.setPosition(50.4f, 50.4f); // shown as 49
  r.events.changed = 0;
  r.b.setPosition(50, 50); // shown as 50
  TEST_ASSERT_TRUE(r.events.changed & SHADE_CHANGED_POSITION);
  TEST_ASSERT_TRUE(r.events.changed & SHADE_CHANGED_TILT_POSITION);
  r.b.setPosition(50.4f, 50.4f);
  r.events.changed = 0;
  r.b.setPosition(50.9f, 50.9f); // still 49
  TEST_ASSERT_FALSE(r.events.changed & (SHADE_CHANGED_POSITION | SHADE_CHANGED_TILT_POSITION));
}
static void test_favorite_where_a_flipped_shade_is_does_not_move_it() {
  Rig r;
  r.settings.flipPosition = true;
  r.b.setPosition(50.4f, -1);
  // Clients see 49 and send it back, stored as 51.
  TEST_ASSERT_TRUE(r.b.setMyPosition(51, -1, r.now));
  TEST_ASSERT_EQUAL(1, r.link.sent.size());
  ASSERT_CMD(somfy_commands::My, r.lastSent().cmd);
  TEST_ASSERT_EQUAL_UINT8(35, r.lastSent().repeat);
  TEST_ASSERT_EQUAL_FLOAT(50.4f, r.st().myPos);
}

int main(int argc, char **argv) {
  UNITY_BEGIN();
  RUN_TEST(test_group_favorite_displaces_position_simmy_and_programming_sequences);
  RUN_TEST(test_group_favorite_consumes_obsolete_deferred_my_without_replay);
  RUN_TEST(test_group_favorite_preserves_already_accepted_tx_outcomes);
  RUN_TEST(test_administration_idle_rejects_a_held_frame_without_side_effects);
  RUN_TEST(test_administration_idle_rejects_a_queued_hold_until_resolved);
  RUN_TEST(test_administration_idle_waits_for_the_stop_outcome);
  RUN_TEST(test_administration_idle_waits_for_favourite_programming);
  RUN_TEST(test_ordinary_group_start_coalesces_target_until_finished);
  RUN_TEST(test_ordinary_group_start_defers_stop_until_finished);
  RUN_TEST(test_dropped_ordinary_start_discards_deferred_stop);
  RUN_TEST(test_pending_group_start_without_outcome_times_out);
  RUN_TEST(test_group_short_target_waits_for_complete_start_without_reversing_estimate);
  RUN_TEST(test_group_partial_start_cancels_timed_stop);
  RUN_TEST(test_group_stop_after_started_cancels_deferred_restart);
  RUN_TEST(test_group_aborted_partial_stop_cancels_deferred_without_second_my);
  RUN_TEST(test_group_flag_preserves_target_and_timed_stop);
  RUN_TEST(test_group_pending_start_never_invents_motion_after_timeout);
  RUN_TEST(test_group_stop_tracks_queue_delay_until_on_air);
  RUN_TEST(test_group_dropped_stop_does_not_report_target_completion);
  RUN_TEST(test_group_refused_automatic_stop_runs_to_limit);
  RUN_TEST(test_group_replacement_stops_before_new_target_and_waits_for_start);
  RUN_TEST(test_group_refused_replacement_keeps_existing_target_stop);
  RUN_TEST(test_group_pending_start_defers_stop_and_retains_latest_request);
  RUN_TEST(test_group_endpoint_pending_start_remains_guarded);
  RUN_TEST(test_group_target_waits_then_stops_each_member_at_own_time);
  RUN_TEST(test_group_target_drop_cancels_without_stop);
  RUN_TEST(test_group_command_cancels_old_target_stop);
  RUN_TEST(test_down_waits_for_the_radio_then_travels);
  RUN_TEST(test_refused_command_moves_nothing);
  RUN_TEST(test_hold_times_out_without_a_radio_event);
  RUN_TEST(test_gpio_command_moves_at_once);
  RUN_TEST(test_same_direction_again_stops_tracking);
  RUN_TEST(test_stop_from_the_web_works_through_the_echo);
  RUN_TEST(test_move_to_target_sends_a_stop_there);
  RUN_TEST(test_dropped_stop_runs_on_to_the_limit);
  RUN_TEST(test_refused_stop_runs_on_to_the_limit);
  RUN_TEST(test_a_step_after_move_to_target_sends_no_stop);
  RUN_TEST(test_a_group_step_after_move_to_target_sends_no_stop);
  RUN_TEST(test_lcd_repeated_toggle_cannot_emit_long_my);
  RUN_TEST(test_toggle_on_a_56_bit_shade_sends_my);
  RUN_TEST(test_flipped_shade_sends_the_other_way);
  RUN_TEST(test_remote_down_and_my_stop);
  RUN_TEST(test_remote_my_when_idle_goes_to_the_favorite_after_half_a_second);
  RUN_TEST(test_remote_my_waits_half_a_second_across_the_millis_wrap);
  RUN_TEST(test_remote_my_held_sets_the_favorite);
  RUN_TEST(test_remote_held_up_on_a_tilt_motor_tilts);
  RUN_TEST(test_remote_step_uses_the_frames_step_size);
  RUN_TEST(test_a_held_step_button_steps_once);
  RUN_TEST(test_web_step_uses_the_step_size_sent);
  RUN_TEST(test_wind_blocks_a_remote_down);
  RUN_TEST(test_wind_retracts_the_shade);
  RUN_TEST(test_sun_flag_frame_turns_it_on_and_saves);
  RUN_TEST(test_integrated_tilt_turns_the_slats_first);
  RUN_TEST(test_today_integrated_tilt_turns_back_after_a_lift_target);
  RUN_TEST(test_tilt_only_lift_stays_down_whatever_the_source);
  RUN_TEST(test_group_down_and_step);
  RUN_TEST(test_group_step_preserves_transmitted_size_for_member_estimates);
  RUN_TEST(test_group_sun_flag_needs_a_sensor);
  RUN_TEST(favorite_observation_revision_catches_fractional_changes_and_return_to_same_position);
  RUN_TEST(test_explicit_favorite_set_and_clear_never_implicitly_move);
  RUN_TEST(test_explicit_favorite_clear_elsewhere_refuses_without_move_or_program);
  RUN_TEST(test_explicit_favorite_tilt_uses_exact_observed_positions);
  RUN_TEST(test_explicit_favorite_rejects_toggle_and_drycontact_commands);
  RUN_TEST(test_explicit_favorite_refused_program_restores_previous_values);
  RUN_TEST(test_set_favorite_here_is_committed_when_all_on_air);
  RUN_TEST(test_set_favorite_dropped_keeps_the_old_one);
  RUN_TEST(test_set_favorite_elsewhere_moves_there_first);
  RUN_TEST(test_sim_my_favorite_moves_to_it);
  RUN_TEST(test_garage_my_toggles_open_and_shut);
  RUN_TEST(test_travel_across_the_millis_wrap);
  RUN_TEST(test_restore_set_position_and_clear_tilt);
  RUN_TEST(test_flipped_remote_press_is_tracked_the_way_the_motor_moves);
  RUN_TEST(test_a_long_held_press_is_announced_once);
  RUN_TEST(test_asking_for_the_favorite_again_clears_it);
  RUN_TEST(test_tilt_only_favorite_never_gets_a_lift);
  RUN_TEST(test_a_new_command_drops_a_favorite_not_reached_yet);
  RUN_TEST(test_long_my_on_the_remote_compares_the_tilt_too);
  RUN_TEST(test_flipped_position_is_published_when_the_shown_number_changes);
  RUN_TEST(test_favorite_where_a_flipped_shade_is_does_not_move_it);
  return UNITY_END();
}
