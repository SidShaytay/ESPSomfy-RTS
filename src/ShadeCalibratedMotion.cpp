#include "ShadeBehaviour.h"

void ShadeBehaviour::beginReferenceRun(uint32_t ticket, uint32_t now) {
  referenceRun = {};
  if(!ticket || !calibratedLift() || !s.referenceRequired || (s.target != 0 && s.target != 100)) return;
  const int8_t direction = s.target == 0 ? -1 : 1;
  const uint32_t total = direction > 0 ? settings.downTime : settings.upTime;
  const LiftRun full(settings.calibration,total,direction > 0 ? 0 : 100,direction,LiftStart::endpoint);
  if(!full.valid()) return;
  referenceRun.ticket = ticket;
  referenceRun.queuedAt = now;
  referenceRun.duration = full.fullCompletionMs();
  referenceRun.direction = direction;
}
void ShadeBehaviour::referenceTxEvent(const somfy_tx_event_t &event) {
  if(!referenceRun.ticket || event.ticket != referenceRun.ticket) return;
  if(event.type == tx_event_t::started && !referenceRun.started) {
    referenceRun.started = true;
    referenceRun.startedAt = event.at;
  } else if(event.type == tx_event_t::finished && referenceRun.started) {
    referenceRun.complete = true;
  } else if(event.type != tx_event_t::started) referenceRun = {};
}
void ShadeBehaviour::updateReferenceRun(uint32_t now) {
  if(!referenceRun.ticket) return;
  // A numeric correction, new command, stop or failed press must never
  // become a successful endpoint just because the old deadline passes.
  if(!s.referenceRequired || s.target != limitTarget(referenceRun.direction) || tx.stopTicket ||
      groupRetargetPending || groupStopAfterStart || groupDeferred ||
      (!referenceRun.complete && now - (referenceRun.started ? referenceRun.startedAt : referenceRun.queuedAt) >= 30000)) {
    referenceRun = {};
    return;
  }
  if(!referenceRun.complete || now - referenceRun.startedAt < referenceRun.duration) return;
  const float endpoint = limitTarget(referenceRun.direction);
  referenceRun = {};
  s.referenceRequired = false;
  s.endpointConfirmed = false; // Estimated from complete travel, not observed motor feedback.
  p_currentPos(endpoint);
  p_direction(0);
  liftDirection = lastLiftDirection = 0;
  settingPos = false;
  resetGroupFlags();
  events.onChanged(SHADE_CHANGED_STATE | SHADE_CHANGED_POSITION);
  events.onSaveWanted();
}

bool ShadeBehaviour::calibratedLift() const {
  return settings.calibration.kind != LiftKind::legacy && settings.tiltType == tilt_types::none;
}
float ShadeBehaviour::liftPosition(float origin, int8_t direction, uint32_t now,
                                    uint32_t since, int32_t total) {
  if(!calibratedLift()) return travelPosition(origin, direction, now - since, total);
  if(!liftDirection || liftDirection != direction) {
    const LiftStart start = origin == 0 || origin == 100 ? LiftStart::endpoint :
      lastLiftDirection && lastLiftDirection != direction ? LiftStart::reversal : LiftStart::interior;
    liftRun = LiftRun(settings.calibration, uint32_t(total), origin, direction, start);
    liftAt = since;
    liftDirection = lastLiftDirection = direction;
  }
  return liftRun.position(now - liftAt);
}
bool ShadeBehaviour::liftReached(float target, uint32_t now) const {
  if(calibratedLift() && liftDirection)
    return now - liftAt >= liftRun.msTo(target);
  return s.direction > 0 ? s.currentPos >= target : s.currentPos <= target;
}
bool ShadeBehaviour::liftSettling(uint32_t now) const {
  return calibratedLift() && liftDirection && s.target == limitTarget(liftDirection) &&
    now - liftAt < liftRun.fullCompletionMs();
}

bool ShadeBehaviour::restsAtRequest(float target) const {
  // The motor runs on until the Stop is on air, so the shade rests just past
  // what was asked. Asking for the same again must not move it back and forth;
  // any other target still does, however close it is.
  return calibratedLift() && !s.referenceRequired && target > 0 && target < 100 &&
    target == restRequest && s.currentPos == restPos && isIdle();
}
bool ShadeBehaviour::startLiftTarget(float target, uint8_t repeat, uint32_t now, uint32_t *ticket) {
  if(ticket) *ticket = 0;
  if(!(target >= 0 && target <= 100)) return false;
  if(target == s.currentPos && target > 0 && target < 100) return true;
  if(restsAtRequest(target)) return true;
  const int8_t direction = target == 0 ? -1 : target == 100 ? 1 : target > s.currentPos ? 1 : -1;
  const auto receipt = transmit(direction > 0 ? somfy_commands::Down : somfy_commands::Up,
      repeat, 0, 0, false, now);
  if(!receipt.sent) return false;
  if(ticket) *ticket = receipt.ticket;
  p_target(target);
  settingPos = target != s.currentPos;
  groupPositioning = true;
  beginGroupStart(receipt.ticket, target == s.currentPos ? 0 : direction, now);
  return true;
}

void ShadeBehaviour::confirmEndpoint(bool closed) {
  cancelPositioning();
  setPosition(closed ? 100 : 0, -1);
  p_direction(0);
  p_tiltDirection(0);
  s.referenceRequired = false;
  s.endpointConfirmed = true;
  events.onSaveWanted();
  events.onChanged(SHADE_CHANGED_STATE);
}

void ShadeBehaviour::requireReference() {
  if(!calibratedLift() || s.referenceRequired) return;
  s.referenceRequired = true;
  s.endpointConfirmed = false;
  events.onChanged(SHADE_CHANGED_STATE | SHADE_CHANGED_POSITION);
  events.onSaveWanted();
}
void ShadeBehaviour::noteLiftStop(uint32_t now) {
  if(calibratedLift() && liftDirection && liftRun.mechanicalPhase(now - liftAt)) requireReference();
}
float ShadeBehaviour::outwardPosition(uint32_t) const {
  if(calibratedLift() && (s.referenceRequired || !isIdle())) {
    if(s.currentPos <= 0) return 1;
    if(s.currentPos >= 100) return 99;
  }
  return s.currentPos;
}

void ShadeBehaviour::invalidateEndpointConfirmation() {
  if(!s.endpointConfirmed) return;
  s.endpointConfirmed = false;
  events.onChanged(SHADE_CHANGED_STATE);
}
