#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// Never show a modal Windows CRT assert dialog (and keep checks enabled in Release).
#undef assert
#define assert(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

#include "../src/config.h"
#include "../src/compensation.h"
#include "../src/calibration.h"
#include "../src/eeprom_store.h"
#include "../src/firmware_state.h"
#include "../src/mpr121.h"
#include "../src/protocol.h"
#include "../src/touch_state.h"

class MemoryEeprom final : public eeprom_store::Backend {
 public:
  MemoryEeprom() { memset(bytes, 0xFF, sizeof(bytes)); }
  uint8_t read(uint16_t address) const override { return bytes[address]; }
  void write(uint16_t address, uint8_t value) override { bytes[address] = value; }
  uint8_t bytes[eeprom_store::SlotSize * eeprom_store::SlotCount];
};

// 记录 commit(slot) 收到的槽号，用于验证 save() 只提交被写的那一槽
//（双槽掉电保护的前提：写新槽不能触发旧槽所在 flash 区域的擦写）。
class TrackingEeprom final : public eeprom_store::Backend {
 public:
  TrackingEeprom() { memset(bytes, 0xFF, sizeof(bytes)); }
  uint8_t read(uint16_t address) const override { return bytes[address]; }
  void write(uint16_t address, uint8_t value) override { bytes[address] = value; }
  void commit(uint8_t slot) override { committedSlots[commits++] = slot; }
  uint8_t bytes[eeprom_store::SlotSize * eeprom_store::SlotCount];
  uint8_t committedSlots[8] = {};
  uint8_t commits = 0;
};

struct CalibrationHardware {
  config::Config installed;
  bool failNext = false;
  uint8_t writes = 0;
};

static bool writeCalibration(void* context, const config::Config& value) {
  CalibrationHardware* hardware = static_cast<CalibrationHardware*>(context);
  ++hardware->writes;
  if (hardware->failNext) {
    hardware->failNext = false;
    return false;
  }
  hardware->installed = value;
  return true;
}

static void checkCalibration() {
  config::Config original = config::defaults();
  uint16_t filtered[touchmap::ChannelCount] = {};
  uint16_t baseline[touchmap::ChannelCount] = {};
  uint16_t acceptedBaselines[touchmap::ChannelCount] = {};
  uint8_t status[touchmap::BoardCount] = {7, 7, 7, 7};
  for (uint8_t channel = 0; channel < touchmap::ChannelCount; ++channel) {
    baseline[channel] = filtered[channel] = 400;
  }
  Calibration run;
  run.start(1, 200, 10, 42);
  assert(run.active() && run.sequence() == 42);
  for (uint8_t sample = 0; sample < 10; ++sample) {
    const uint32_t time = static_cast<uint32_t>(10 + sample * 20);
    assert(run.due(time));
    run.observe(time, original, filtered, baseline, status, true);
    assert(!run.due(time));
  }
  assert(!run.complete(209) && run.complete(210));
  config::Config candidate = {};
  uint8_t reason = 0xFF;
  assert(run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureNone);
  assert(candidate.boards[1].baseThreshold == 27);
  assert(firmware_state::thresholdForChannel(candidate, 1, 2) == 8);
  assert(firmware_state::thresholdForChannel(candidate, 1, 9) == 27);
  for (uint8_t channel = 0; channel < touchmap::ChannelCount; ++channel) {
    assert(acceptedBaselines[channel] == 400);
  }

  CalibrationHardware hardware;
  hardware.installed = original;
  config::Config applied = original;
  config::Config staged = original;
  staged.boards[0].baseThreshold = 88;
  hardware.failNext = true;
  assert(!calibration_validation::apply(candidate, &applied, &staged,
                                        writeCalibration, &hardware));
  assert(hardware.writes == 2);
  assert(applied.boards[1].baseThreshold == 20 && staged.boards[0].baseThreshold == 88);
  assert(hardware.installed.boards[1].baseThreshold == 20);
  assert(calibration_validation::apply(candidate, &applied, &staged,
                                       writeCalibration, &hardware));
  assert(applied.boards[1].baseThreshold == 27 && staged.boards[0].baseThreshold == 88);

  // 单次超出守护值不再认定为触摸：必须连续 TouchConsecutiveSamples 次才失败。
  run.start(1, 200, 0, 43);
  filtered[0] = 380;
  run.observe(0, original, filtered, baseline, status, true);
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  // 只有 1 个有效样本，且未达去抖次数 → 不是 TouchDetected，而是样本不足。
  assert(reason != calibration_validation::FailureTouchDetected);

  // 连续多次保持按下 → 才判定 TouchDetected。
  run.start(1, 200, 0, 43);
  filtered[0] = 380;
  for (uint8_t sample = 0; sample < calibration_validation::TouchConsecutiveSamples; ++sample) {
    run.observe(sample * 20, original, filtered, baseline, status, true);
  }
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureTouchDetected);

  // 间歇抖动（中间恢复）应清零计数，不构成触摸。
  run.start(1, 200, 0, 43);
  filtered[0] = 380;
  run.observe(0, original, filtered, baseline, status, true);
  filtered[0] = 400;
  run.observe(20, original, filtered, baseline, status, true);
  filtered[0] = 380;
  run.observe(40, original, filtered, baseline, status, true);
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason != calibration_validation::FailureTouchDetected);
  filtered[0] = 400;

  run.start(1, 200, 0, 44);
  baseline[47] = 0;
  run.observe(0, original, filtered, baseline, status, true);
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureHardwareMissing);
  baseline[47] = 400;

  run.start(1, 200, 0, 45);
  for (uint8_t sample = 0; sample < 10; ++sample) {
    filtered[47] = sample == 1 ? 412 : 400;
    run.observe(sample * 20, original, filtered, baseline, status, true);
  }
  filtered[47] = 400;
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureNoisy ||
         reason == calibration_validation::FailureTouchDetected);
  filtered[47] = 400;

  run.start(1, 100, 0, 46);
  for (uint8_t sample = 0; sample < 5; ++sample) {
    run.observe(sample * 20, original, filtered, baseline, status, true);
  }
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureTimeout);
  run.cancel();
  assert(!run.active() && !run.due(200) && !run.complete(200));
  run.start(1, 200, 0, 47);
  run.observe(0, original, filtered, baseline, status, false);
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureHardwareMissing);
  run.start(1, 200, 0, 48);
  status[1] |= 8;
  run.observe(0, original, filtered, baseline, status, true);
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureI2cError);
  status[1] &= static_cast<uint8_t>(~8U);

  // 瞬时无效读数（filtered/baseline 为 0）必须被丢弃而不是立刻让整次校准失败：
  // 只有连续无效采样达到 MaxTransientSamples 才算硬件缺失。这是「校准经常不工作」的核心修复。
  run.start(1, 200, 0, 49);
  for (uint8_t sample = 0; sample < 8; ++sample) {
    const bool glitch = sample == 2 || sample == 5;
    filtered[10] = glitch ? 0 : 400;
    baseline[10] = glitch ? 0 : 400;
    run.observe(sample * 20, original, filtered, baseline, status, true);
  }
  filtered[10] = 400;
  baseline[10] = 400;
  // 6 个有效样本少于 MinimumSamples=10，因此是 Timeout 而不是 HardwareMissing：
  // 关键在于两次 0 读数没有把失败原因污染成 HardwareMissing。
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureTimeout);

  // 连续无效采样超过阈值才判硬件缺失。
  run.start(1, 200, 0, 50);
  for (uint8_t sample = 0;
       sample < calibration_validation::MaxTransientSamples; ++sample) {
    filtered[10] = 0;
    run.observe(sample * 20, original, filtered, baseline, status, true);
  }
  filtered[10] = 400;
  assert(!run.finish(original, &candidate, acceptedBaselines, &reason));
  assert(reason == calibration_validation::FailureHardwareMissing);
}

static void checkVector(uint8_t key, const uint8_t expected[7]) {
  bool keys[protocol::KeyCount] = {};
  keys[key] = true;
  uint8_t frame[protocol::LegacyFrameLength] = {};
  protocol::encodeLegacyGameFrame(keys, frame);
  assert(frame[0] == '(' && frame[8] == ')');
  assert(memcmp(frame + 1, expected, 7) == 0);
}

static void checkAllLegacyVectors() {
  const uint8_t expected[protocol::KeyCount][7] = {
      {1, 0, 0, 0, 0, 0, 0}, {2, 0, 0, 0, 0, 0, 0}, {4, 0, 0, 0, 0, 0, 0},
      {8, 0, 0, 0, 0, 0, 0}, {0x10, 0, 0, 0, 0, 0, 0}, {0, 1, 0, 0, 0, 0, 0},
      {0, 2, 0, 0, 0, 0, 0}, {0, 4, 0, 0, 0, 0, 0}, {0, 8, 0, 0, 0, 0, 0},
      {0, 0x10, 0, 0, 0, 0, 0}, {0, 0, 1, 0, 0, 0, 0}, {0, 0, 2, 0, 0, 0, 0},
      {0, 0, 4, 0, 0, 0, 0}, {0, 0, 8, 0, 0, 0, 0}, {0, 0, 0x10, 0, 0, 0, 0},
      {0, 0, 0, 1, 0, 0, 0}, {0, 0, 0, 2, 0, 0, 0}, {0, 0, 0, 4, 0, 0, 0},
      {0, 0, 0, 8, 0, 0, 0}, {0, 0, 0, 0x10, 0, 0, 0}, {0, 0, 0, 0, 1, 0, 0},
      {0, 0, 0, 0, 2, 0, 0}, {0, 0, 0, 0, 4, 0, 0}, {0, 0, 0, 0, 8, 0, 0},
      {0, 0, 0, 0, 0x10, 0, 0}, {0, 0, 0, 0, 0, 1, 0}, {0, 0, 0, 0, 0, 2, 0},
      {0, 0, 0, 0, 0, 4, 0}, {0, 0, 0, 0, 0, 8, 0}, {0, 0, 0, 0, 0, 0x10, 0},
      {0, 0, 0, 0, 0, 0, 1}, {0, 0, 0, 0, 0, 0, 2}, {0, 0, 0, 0, 0, 0, 4},
      {0, 0, 0, 0, 0, 0, 8},
  };
  for (uint8_t key = 0; key < protocol::KeyCount; ++key) {
    checkVector(key, expected[key]);
  }
}

static void checkProtocolBoundaries() {
  assert(protocol::isSupportedVersion(0x10));
  assert(protocol::isSupportedVersion(0x1F));
  assert(!protocol::isSupportedVersion(0x20));
  assert(protocol::validPayloadLength(protocol::TypeCalibrate, 3));
  assert(!protocol::validPayloadLength(protocol::TypeCalibrate, 2));
  assert(protocol::validPayloadLength(protocol::TypeStreamStart, 2));
  assert(!protocol::validPayloadLength(protocol::TypeStreamStart, 3));

  uint8_t frame[protocol::MaxFrameLength] = {};
  uint16_t length = 0;
  assert(protocol::encodeFrame(protocol::TypeVersion, 0, nullptr, 0, frame, sizeof(frame),
                               &length));
  protocol::Frame decoded = {};
  protocol::FrameParser parser;
  for (uint16_t i = 0; i < length; ++i) {
    const protocol::FrameResult result = parser.feed(frame[i], i, &decoded);
    if (i + 1 == length) assert(result == protocol::FrameResult::Complete);
  }
  assert(!parser.active());

  parser.reset();
  assert(parser.feed(protocol::Sync0, 10, &decoded) == protocol::FrameResult::None);
  assert(parser.active());
  assert(parser.feed(protocol::Sync1, 260, &decoded) == protocol::FrameResult::None);
  assert(!parser.active());
  for (uint16_t i = 0; i < length; ++i) {
    const protocol::FrameResult result = parser.feed(frame[i], 300 + i, &decoded);
    if (i + 1 == length) assert(result == protocol::FrameResult::Complete);
  }

  uint8_t badCrc[protocol::MaxFrameLength] = {};
  memcpy(badCrc, frame, length);
  badCrc[length - 1] ^= 0x01;
  parser.reset();
  for (uint16_t i = 0; i < length; ++i) {
    const protocol::FrameResult result = parser.feed(badCrc[i], 400 + i, &decoded);
    if (i + 1 == length) assert(result == protocol::FrameResult::BadCrc);
  }
  while (parser.hasPending()) {
    assert(parser.pollPending(500, &decoded) != protocol::FrameResult::Complete);
  }
  for (uint16_t i = 0; i < length; ++i) {
    const protocol::FrameResult result = parser.feed(frame[i], 500 + i, &decoded);
    if (i + 1 == length) assert(result == protocol::FrameResult::Complete);
  }

  const uint8_t oversizedHeader[] = {protocol::Sync0, protocol::Sync1, protocol::Version,
                                     protocol::TypeGetConfig, 0, 0, 1, 1};
  parser.reset();
  for (uint8_t i = 0; i < sizeof(oversizedHeader); ++i) {
    const protocol::FrameResult result = parser.feed(oversizedHeader[i], 600 + i, &decoded);
    if (i + 1 == sizeof(oversizedHeader)) assert(result == protocol::FrameResult::BadLength);
  }
  const uint8_t invalidHeader[] = {protocol::Sync0, protocol::Sync1, 0x20,
                                   protocol::TypeGetConfig, 0x34, 0x12, 0, 0};
  parser.reset();
  for (uint8_t i = 0; i < sizeof(invalidHeader); ++i) {
    const protocol::FrameResult result = parser.feed(invalidHeader[i], 700 + i, &decoded);
    if (i + 1 == sizeof(invalidHeader)) assert(result == protocol::FrameResult::BadVersion);
  }

  assert(firmware_state::classifySequence(false, 7, 1, 2, 7, 1, 2) ==
         firmware_state::SequenceDecision::Execute);
  assert(firmware_state::classifySequence(true, 7, 1, 2, 7, 1, 2) ==
         firmware_state::SequenceDecision::Replay);
  assert(firmware_state::classifySequence(true, 7, 1, 3, 7, 1, 2) ==
         firmware_state::SequenceDecision::Conflict);
  assert(firmware_state::classifySequence(true, 7, 2, 2, 7, 1, 2) ==
         firmware_state::SequenceDecision::Conflict);
  assert(firmware_state::classifySequence(true, 0, 1, 2, 0xFFFF, 1, 2) ==
         firmware_state::SequenceDecision::Execute);
}

static void checkConfigurationAndState() {
  config::Config value = config::defaults();
  assert(config::validate(value));
  value.boards[0].baseThreshold = 0;
  assert(!config::validate(value));
  value = config::defaults();
  value.boards[0].touchDebounce = 8;
  assert(!config::validate(value));
  value = config::defaults();
  value.boards[0].releaseDebounce = 8;
  assert(!config::validate(value));
  value = config::defaults();
  value.boards[0].sfi = 4;
  assert(!config::validate(value));
  value = config::defaults();
  value.boards[0].esi = 8;
  assert(!config::validate(value));
  value = config::defaults();
  value.boards[0].sensOffset = 127;
  value.electrodeOffsets[0] = 127;
  assert(config::validate(value));
  assert(config::touchDelta(value, 0, 127) == 274);
  value.boards[0].baseThreshold = 255;
  value.boards[0].sensOffset = 127;
  assert(config::touchDelta(value, 0, 127) == 509);
  assert(config::touchDelta(value, 99, 0) == 1);
  assert(config::releaseDelta(1, 4) == 0);
  assert(config::releaseDelta(20, 4) == 16);

  assert(firmware_state::statusForRequest(firmware_state::Mode::Game,
                                          protocol::TypeGetConfig) == protocol::StatusOk);
  assert(firmware_state::statusForRequest(firmware_state::Mode::ConfigIdle,
                                          protocol::TypeStreamStop) == protocol::StatusIllegalState);
  assert(firmware_state::statusForRequest(firmware_state::Mode::Streaming,
                                          protocol::TypeStreamStop) == protocol::StatusOk);
  assert(firmware_state::statusForRequest(firmware_state::Mode::Streaming,
                                          protocol::TypeGetConfig) == protocol::StatusBusy);
  assert(firmware_state::statusForRequest(firmware_state::Mode::Calibrating,
                                          protocol::TypeVersion) == protocol::StatusOk);
  assert(firmware_state::statusForRequest(firmware_state::Mode::Calibrating,
                                          protocol::TypeApplyConfig) == protocol::StatusBusy);
}

static void checkDebugPayload() {
  bool keys[protocol::KeyCount] = {};
  keys[0] = true;
  keys[33] = true;
  uint16_t filtered[touchmap::ChannelCount] = {};
  uint16_t baseline[touchmap::ChannelCount] = {};
  for (uint8_t i = 0; i < touchmap::ChannelCount; ++i) {
    filtered[i] = static_cast<uint16_t>(0x100 + i);
    baseline[i] = static_cast<uint16_t>(0x200 + i);
  }
  const uint8_t status[touchmap::BoardCount] = {1, 3, 7, 15};
  uint8_t payload[firmware_state::DebugPayloadLength] = {};
  assert(firmware_state::encodeDebugPayload(0x78563412, keys, filtered, baseline, status,
                                            0xABCD, payload, sizeof(payload)));
  assert(payload[0] == 0x12 && payload[1] == 0x34 && payload[2] == 0x56 && payload[3] == 0x78);
  assert(payload[4] == 1 && payload[5] == 0 && payload[6] == 0 && payload[7] == 0 &&
         payload[8] == 2);
  assert(payload[9] == 0 && payload[10] == 1);
  assert(payload[9 + 47 * 2] == 47 + 0x00 && payload[10 + 47 * 2] == 1);
  assert(payload[105] == 0 && payload[106] == 2);
  assert(payload[105 + 47 * 2] == 47 && payload[106 + 47 * 2] == 2);
  assert(memcmp(payload + 201, status, sizeof(status)) == 0);
  assert(payload[205] == 0xCD && payload[206] == 0xAB);
  assert(!firmware_state::encodeDebugPayload(0, keys, filtered, baseline, status, 0, payload, 206));
}

// 掩码调试帧（0x91）编码：按 field_mask 逐字段校验布局与值。
static void checkMaskedDebugPayload() {
  bool keys[protocol::KeyCount] = {};
  keys[0] = true;
  keys[33] = true;
  uint16_t filtered[touchmap::ChannelCount] = {};
  uint16_t baseline[touchmap::ChannelCount] = {};
  for (uint8_t i = 0; i < touchmap::ChannelCount; ++i) {
    filtered[i] = static_cast<uint16_t>(0x100 + i);
    baseline[i] = static_cast<uint16_t>(0x200 + i);  // 4 的倍数（8 位寄存器 ×4）
  }
  const uint8_t status[touchmap::BoardCount] = {7, 7, 7, 7};
  const uint8_t thresholds[touchmap::KeyCount] = {};

  // 只留 filtered：mask + ts + 96 = 101
  {
    const uint8_t mask = firmware_state::FieldMaskFiltered;
    assert(firmware_state::maskedDebugPayloadSize(mask) == 101);
    uint8_t payload[firmware_state::MaxMaskedDebugPayloadLength] = {};
    assert(firmware_state::encodeMaskedDebugPayload(mask, 0x78563412, keys, filtered, baseline,
                                                    status, 0, 0, thresholds, 0, payload, sizeof(payload)));
    assert(payload[0] == mask);
    assert(payload[1] == 0x12 && payload[4] == 0x78);
    assert(payload[5] == 0x00 && payload[6] == 0x01);  // filtered[0] = 0x100
    assert(payload[5 + 94] == 47 && payload[5 + 95] == 0x01);  // filtered[47] = 0x12F
    assert(payload[101] == 0);  // 负载止于 size=101，之后是清零缓冲
  }

  // 全字段（含 extended）：204
  {
    const uint8_t mask = 0x1F;
    assert(firmware_state::maskedDebugPayloadSize(mask) == 204);
    uint8_t payload[firmware_state::MaxMaskedDebugPayloadLength] = {};
    uint8_t thresholds2[touchmap::KeyCount] = {};
    for (uint8_t i = 0; i < touchmap::KeyCount; ++i) thresholds2[i] = static_cast<uint8_t>(i);
    assert(firmware_state::encodeMaskedDebugPayload(mask, 1, keys, filtered, baseline, status,
                                                    0xABCD, 0x4000000001ULL, thresholds2,
                                                    0x4000000002ULL, payload, sizeof(payload)));
    assert(payload[0] == mask);
    assert(payload[5] == 1 && payload[9] == 2);  // key0 → bit0；key33 → bit33
    assert(payload[106] == 0x80 && payload[107] == 0x80);  // baseline[1]=0x201>>2=0x80（baseline[i]=0x200+i，i=0..3 都落在 0x80）
    assert(payload[106 + 47] == static_cast<uint8_t>((0x200 + 47) >> 2));
    assert(payload[155] == 7 && payload[158] == 0xCD && payload[159] == 0xAB);  // status + i2c
    assert(payload[160] == 1 && payload[164] == 0x40);  // hw_touch 低 5B
    assert(payload[165] == 0);  // thresholds[0] = 0
    assert(payload[165 + 33] == 33);
    assert(payload[199] == 2 && payload[203] == 0x40);  // active bits 低 5B
  }

  // 容量不足 / 空 mask / 含保留位 一律拒绝
  {
    uint8_t small[10] = {};
    assert(!firmware_state::encodeMaskedDebugPayload(0x1F, 0, keys, filtered, baseline, status,
                                                     0, 0, thresholds, 0, small, sizeof(small)));
    assert(!firmware_state::encodeMaskedDebugPayload(0, 0, keys, filtered, baseline, status,
                                                     0, 0, thresholds, 0, small, sizeof(small)));
    // 0x1F 之外的位没有定义：宁可拒编，也不要产出一帧读方无法解析的负载
    uint8_t full[firmware_state::MaxMaskedDebugPayloadLength] = {};
    assert(!firmware_state::encodeMaskedDebugPayload(0x1F | 0x20, 0, keys, filtered, baseline,
                                                     status, 0, 0, thresholds, 0, full,
                                                     sizeof(full)));
    assert(!firmware_state::encodeMaskedDebugPayload(0x80, 0, keys, filtered, baseline, status,
                                                     0, 0, thresholds, 0, full, sizeof(full)));
  }
}

static void checkDebugPayloadKeyOrder() {
  bool keys[protocol::KeyCount] = {};
  keys[0] = true;
  keys[33] = true;
  uint16_t filteredValues[touchmap::ChannelCount] = {};
  uint16_t baselineValues[touchmap::ChannelCount] = {};
  const uint8_t status[touchmap::BoardCount] = {};
  uint8_t payload[firmware_state::DebugPayloadLength] = {};
  assert(firmware_state::encodeDebugPayload(0, keys, filteredValues, baselineValues, status,
                                            0, payload, sizeof(payload)));
  assert(payload[4] == 1 && payload[5] == 0 && payload[6] == 0 && payload[7] == 0 &&
         payload[8] == 2);
}

static void checkTouchStateBoundaries() {
  Mpr121Hardware hardware;
  assert(hardware.begin());
  config::Config value = config::defaults();
  const touchmap::KeyMapping mapping = touchmap::Keys[0];
  const uint16_t baseline = 400;
  const uint16_t delta = config::touchDelta(value, mapping.board, value.electrodeOffsets[0]);
  const uint16_t release = config::releaseDelta(delta, mpr121_validation::SoftwareHysteresis);
  hardware.setHostSample(mapping.board, mapping.channel, baseline - delta, baseline);
  TouchState state;
  state.reset();
  state.update(hardware, value);
  assert(!state.keys()[0]);
  state.update(hardware, value);
  assert(state.keys()[0]);
  hardware.setHostSample(mapping.board, mapping.channel, baseline - release - 1, baseline);
  state.update(hardware, value);
  assert(state.keys()[0]);
  hardware.setHostSample(mapping.board, mapping.channel, baseline - release, baseline);
  state.update(hardware, value);
  assert(state.keys()[0]);
  state.update(hardware, value);
  assert(!state.keys()[0]);
}

static void checkCompensation() {
  config::Config cfg = config::defaults();
  const uint8_t key = 33;
  const uint8_t board = touchmap::UnpackBoard(cfg.keyMap[key]);
  cfg.boards[board].baseThreshold = 28;
  cfg.electrodeOffsets[key] = 0;
  cfg.compensationMode = 2;
  cfg.compensationKeys[4] = 2;
  uint32_t now = 0;
  Compensation detector;
  auto feed = [&](int drop, int duration, bool hw = true) {
    for (int i = 0; i < duration; i += 8) {
      now += 8;
      detector.observe(key, now, hw, 720 - drop, 720, true, cfg);
    }
  };
  auto pulse = [&](int peak) {
    feed(peak, 16); feed(peak - 8, 8); feed(41, 440);
  };
  feed(41, 1200);
  assert(detector.threshold(key) == 0 && detector.output(key, true, cfg));
  pulse(80);
  assert(detector.threshold(key) == 0);  // One cycle never suffices.
  pulse(72);
  assert(detector.threshold(key) == 14);  // absolute 56, release 52
  assert(!detector.output(key, true, cfg));
  feed(72, 32);
  assert(detector.output(key, true, cfg));
  feed(41, 32);
  assert(!detector.output(key, true, cfg));  // no slow settling on subsequent releases
  cfg.compensationMode = 1;
  assert(detector.output(key, true, cfg));  // Observe never overrides hardware.
  cfg.compensationMode = 0;
  assert(detector.output(key, true, cfg));
  cfg.compensationMode = 2;
  feed(0, 640, false);
  assert(detector.threshold(key) == 0);  // Original idle recovered.
  detector.reset();
  feed(41, 1200); pulse(65); pulse(65);
  assert(detector.threshold(key) == 0);  // Not enough weak-touch margin.
  detector.reset();
  feed(41, 1200); feed(110, 400); feed(41, 500); feed(110, 400); feed(41, 500);
  assert(detector.threshold(key) == 0);  // Broad holds cannot authorize compensation.
  detector.reset();
  feed(41, 1200); feed(110, 8); feed(41, 500); feed(110, 8); feed(41, 500);
  assert(detector.threshold(key) == 0);  // Single-sample spikes are not full pulses.
  detector.reset();
  feed(41, 1200); pulse(80); pulse(80);
  assert(detector.threshold(key) != 0);
  now += 80; feed(41, 8);
  assert(detector.threshold(key) == 0 && detector.output(key, true, cfg));
  now = 0xFFFFFC00UL;
  detector.reset(); feed(41, 1200); pulse(80); pulse(80);
  assert(detector.threshold(key) == 14);  // millis wrap is harmless.
  detector.observe(key, now + 8, true, 679, 720, false, cfg);
  assert(detector.threshold(key) == 0);
  detector.reset(); feed(41, 1200); pulse(80); pulse(80);
  detector.observe(key, now + 8, true, 687, 728, true, cfg);
  assert(detector.threshold(key) == 0);  // Moving baseline invalidates old evidence.
  detector.reset(); feed(41, 1200); pulse(80); feed(41, 11000); pulse(80);
  assert(detector.threshold(key) == 0);  // Old isolated evidence expires.
  detector.reset(); feed(160, 1200);
  feed(240, 16); feed(220, 8); feed(160, 440);
  feed(240, 16); feed(220, 8); feed(160, 440);
  assert(detector.threshold(key) == 0);  // Never exceed the absolute lift ceiling.
  detector.reset(); feed(41, 1200);
  for (int repeat = 0; repeat < 3; ++repeat) {
    for (int drop = 41; drop <= 90; drop += 2) feed(drop, 8);
    for (int drop = 90; drop >= 42; drop -= 2) feed(drop, 8);
    feed(41, 500);
  }
  assert(detector.threshold(key) == 0);  // Slow area changes are not sharp pulses.
  cfg.compensationKeys[4] = 0;
  detector.reset(); feed(41, 1200); pulse(80); pulse(80);
  assert(detector.threshold(key) == 0 && detector.output(key, true, cfg));
  cfg.compensationKeys[4] = 2;

  // Schema 2 and its CRC-protected dual-slot records migrate without losing mapping.
  uint8_t blob[config::BlobLength] = {};
  assert(config::serialize(cfg, blob, sizeof(blob)));
  blob[0] = 2;
  config::Config migrated;
  assert(config::deserialize(blob, 93, &migrated));
  assert(migrated.compensationMode == 0 && migrated.keyMap[key] == cfg.keyMap[key]);
  MemoryEeprom memory;
  uint8_t* record = memory.bytes;
  record[0] = 0x41; record[1] = 0x4D; record[2] = 1; record[3] = 0xA5;
  record[4] = 103; record[5] = 0; record[6] = 7; record[7] = record[8] = record[9] = 0;
  memcpy(record + 10, blob, 93);
  uint8_t crcInput[102];
  memcpy(crcInput, record, 3); memcpy(crcInput + 3, record + 4, 99);
  const uint16_t crc = protocol::crc16Ccitt(crcInput, sizeof(crcInput));
  record[103] = crc; record[104] = crc >> 8;
  uint32_t gen; bool persisted;
  assert(eeprom_store::load(memory, &migrated, &gen, &persisted));
  assert(persisted && gen == 7 && migrated.compensationMode == 0);
  assert(eeprom_store::save(memory, cfg, 8, 1));
  assert(eeprom_store::load(memory, &migrated, &gen, &persisted));
  assert(persisted && gen == 8 && migrated.compensationMode == 2 && migrated.compensationKeys[4] == 2);
  memory.bytes[128 + eeprom_store::RecordLength] ^= 1;
  assert(eeprom_store::load(memory, &migrated, &gen, &persisted));
  assert(persisted && gen == 7);  // Failed new save retains valid old schema slot.
}

int main() {
  checkCompensation();
  const uint8_t crcInput[] = "123456789";
  assert(protocol::crc16Ccitt(crcInput, 9) == 0x29B1);
  uint8_t frame[protocol::MaxFrameLength] = {};
  uint16_t frameLength = 0;
  uint8_t payload[256] = {};
  assert(protocol::encodeFrame(0x01, 0, payload, 256, frame, sizeof(frame), &frameLength));
  assert(frameLength == 266);
  assert(!protocol::encodeFrame(0x01, 0, payload, 257, frame, sizeof(frame), &frameLength));
  protocol::Frame decoded = {};
  assert(protocol::decodeFrame(frame, frameLength, &decoded) == protocol::FrameResult::Complete);
  assert(decoded.length == 256);
  frame[6] = 0;
  frame[7] = 0;
  assert(protocol::decodeFrame(frame, frameLength, &decoded) == protocol::FrameResult::BadLength);
  frame[6] = 0;
  frame[7] = 1;
  frame[frameLength - 1] ^= 1;
  assert(protocol::decodeFrame(frame, frameLength, &decoded) == protocol::FrameResult::BadCrc);
  frame[frameLength - 1] ^= 1;

  uint8_t minorFrame[protocol::MaxFrameLength] = {};
  memcpy(minorFrame, frame, frameLength);
  minorFrame[2] = 0x11;
  const uint16_t minorCrc = protocol::crc16Ccitt(minorFrame + 2, frameLength - 4);
  minorFrame[frameLength - 2] = static_cast<uint8_t>(minorCrc);
  minorFrame[frameLength - 1] = static_cast<uint8_t>(minorCrc >> 8);
  assert(protocol::decodeFrame(minorFrame, frameLength, &decoded) == protocol::FrameResult::Complete);

  protocol::FrameParser parser;
  for (uint16_t i = 0; i < frameLength; ++i) {
    const protocol::FrameResult result = parser.feed(frame[i], i, &decoded);
    if (i + 1 == frameLength) assert(result == protocol::FrameResult::Complete);
  }
  parser.reset();
  assert(parser.feed(protocol::Sync0, 0, &decoded) == protocol::FrameResult::None);
  assert(parser.feed(protocol::Sync0, 1, &decoded) == protocol::FrameResult::None);
  assert(parser.feed(protocol::Sync1, 2, &decoded) == protocol::FrameResult::None);
  assert(parser.feed(0x10, 300, &decoded) == protocol::FrameResult::None);

  parser.reset();
  assert(parser.feed(protocol::Sync0, 0, &decoded) == protocol::FrameResult::None);
  assert(parser.feed(protocol::Sync0, 250, &decoded) == protocol::FrameResult::None);
  assert(parser.feed(protocol::Sync1, 251, &decoded) == protocol::FrameResult::None);
  uint8_t shortFrame[16] = {};
  uint16_t shortLength = 0;
  assert(protocol::encodeFrame(protocol::TypeVersion, 0x44, nullptr, 0,
                               shortFrame, sizeof(shortFrame), &shortLength));
  for (uint16_t i = 2; i < shortLength; ++i) {
    const protocol::FrameResult result = parser.feed(shortFrame[i], 251 + i - 1, &decoded);
    if (i + 1 == shortLength) assert(result == protocol::FrameResult::Complete);
  }

  parser.reset();
  const uint8_t badHeader[] = {protocol::Sync0, protocol::Sync1, 0x20, 0x77,
                               0x34, 0x12, 0, 0};
  for (uint8_t i = 0; i < sizeof(badHeader); ++i) {
    const protocol::FrameResult result = parser.feed(badHeader[i], 0, &decoded);
    if (i == sizeof(badHeader) - 1) {
      assert(result == protocol::FrameResult::BadVersion);
      assert(decoded.type == 0x77 && decoded.sequence == 0x1234);
    }
  }
  assert(protocol::isKnownRequestType(protocol::TypeApplyConfig));
  assert(!protocol::isKnownRequestType(0x7E));
  assert(protocol::validPayloadLength(protocol::TypeSetConfig, config::BlobLength));
  assert(!protocol::validPayloadLength(protocol::TypeSetConfig,
                                       config::BlobLength - 1));

  checkCalibration();
  checkProtocolBoundaries();
  checkConfigurationAndState();
  checkDebugPayloadKeyOrder();
  checkDebugPayload();
  checkMaskedDebugPayload();
  checkTouchStateBoundaries();

  config::Config value = config::defaults();
  uint8_t blob[config::BlobLength] = {};
  assert(config::serialize(value, blob, sizeof(blob)));
  assert(sizeof(blob) == 99 && blob[0] == config::Schema);
  config::Config roundTrip = {};
  assert(config::deserialize(blob, sizeof(blob), &roundTrip));
  assert(roundTrip.boards[0].baseThreshold == 20);
  for (uint8_t key = 0; key < touchmap::KeyCount; ++key) {
    assert(roundTrip.keyMap[key] == touchmap::DefaultKeyMap[key]);
  }
  blob[0] = 4;
  assert(!config::deserialize(blob, sizeof(blob), &roundTrip));
  blob[0] = config::Schema;
  blob[1 + 1] = 0x80;
  assert(!config::deserialize(blob, sizeof(blob), &roundTrip));

  // keyMap 校验：非法 board/channel 与重复映射都必须被拒绝。
  config::Config mapping = config::defaults();
  assert(config::validate(mapping));
  mapping = config::defaults();
  mapping.keyMap[0] = touchmap::PackMapping(4, 0);
  assert(!config::validate(mapping));
  mapping = config::defaults();
  mapping.keyMap[0] = touchmap::PackMapping(0, 12);
  assert(!config::validate(mapping));
  mapping = config::defaults();
  mapping.keyMap[0] = mapping.keyMap[1];
  assert(!config::validate(mapping));

  // 通道 ↔ 按键 反向查找与默认焊接顺序一致。
  config::Config defaults = config::defaults();
  assert(config::keyForChannel(defaults, 0, 0) == 7);
  assert(config::keyForChannel(defaults, 3, 4) == 0);
  assert(config::keyForChannel(defaults, 0, 9) == -1);
  assert(config::electrodeOffsetForChannel(defaults, 0, 9) == 0);
  assert(config::electrodeOffsetForChannel(defaults, 0, 0) ==
         defaults.electrodeOffsets[7]);

  // 重映射：把 A1（key 0）改到 board 0/channel 8，阈值方向随新通道走。
  config::Config remapped = config::defaults();
  remapped.keyMap[0] = touchmap::PackMapping(0, 8);
  remapped.electrodeOffsets[0] = -8;
  assert(config::validate(remapped));
  assert(config::electrodeOffsetForChannel(remapped, 0, 8) == -8);
  assert(config::keyForChannel(remapped, 0, 8) == 0);
  assert(firmware_state::thresholdForChannel(remapped, 0, 8) ==
         static_cast<uint16_t>(20 - 8));
  {
    const uint16_t remappedTouched[touchmap::BoardCount] = {1u << 8, 0, 0, 0};
    TouchState state;
    state.reset();
    state.applyHardware(remapped, remappedTouched);
    assert(state.keys()[0]);
    assert(!state.keys()[1]);
    // 同一触摸位在默认映射下不再是 A1（默认 A1 在 board3/channel4）。
    state.applyHardware(defaults, remappedTouched);
    assert(!state.keys()[0]);
  }

  uint8_t hardwareThreshold = 0;
  assert(mpr121_validation::toHardwareThreshold(1, &hardwareThreshold) &&
         hardwareThreshold == 1);
  assert(mpr121_validation::toHardwareThreshold(4, &hardwareThreshold) &&
         hardwareThreshold == 1);
  assert(mpr121_validation::toHardwareThreshold(5, &hardwareThreshold) &&
         hardwareThreshold == 2);
  assert(mpr121_validation::toHardwareThreshold(1020, &hardwareThreshold) &&
         hardwareThreshold == 255);
  assert(!mpr121_validation::toHardwareThreshold(1021, &hardwareThreshold));
  assert(!mpr121_validation::toHardwareThreshold(1023, &hardwareThreshold));

  Mpr121Hardware hardware;
  assert(hardware.begin());
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    for (uint8_t channel = 0; channel < 12; ++channel) {
      const uint16_t sample = static_cast<uint16_t>(board * 100 + channel);
      hardware.setHostSample(board, channel, sample, static_cast<uint16_t>(sample + 1));
      assert(hardware.filtered(board, channel) == sample);
      assert(hardware.baseline(board, channel) == sample + 1);
    }
  }
  hardware.recordI2cError(2);
  hardware.recordI2cError(2);
  hardware.recordI2cError(0);
  assert(hardware.i2cErrors() == 3);
  uint16_t hardwareFiltered[touchmap::ChannelCount] = {};
  uint16_t hardwareBaseline[touchmap::ChannelCount] = {};
  uint8_t hardwareStatus[touchmap::BoardCount] = {};
  hardware.snapshot(hardwareFiltered, hardwareBaseline, hardwareStatus);
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    assert((hardwareStatus[board] & 0x07) == 0x07);
    assert((hardwareStatus[board] & 0x08) == ((board == 0 || board == 2) ? 0x08 : 0));
    for (uint8_t channel = 0; channel < 12; ++channel) {
      const uint8_t index = static_cast<uint8_t>(board * 12 + channel);
      const uint16_t sample = static_cast<uint16_t>(board * 100 + channel);
      assert(hardwareFiltered[index] == sample);
      assert(hardwareBaseline[index] == sample + 1);
    }
  }
  memset(hardwareStatus, 0, sizeof(hardwareStatus));
  hardware.snapshot(hardwareFiltered, hardwareBaseline, hardwareStatus);
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    assert((hardwareStatus[board] & 0x08) == 0);
  }

  MemoryEeprom memory;
  assert(eeprom_store::save(memory, value, 1, 0));
  assert(memory.bytes[3] == eeprom_store::CommitMarker);
  config::Config loaded = {};
  uint32_t generation = 0;
  bool persisted = false;
  uint8_t activeSlot = 0xFF;
  assert(eeprom_store::load(memory, &loaded, &generation, &persisted, &activeSlot));
  assert(persisted && generation == 1 && loaded.boards[0].baseThreshold == 20);
  assert(activeSlot == 0);
  assert(eeprom_store::RecordLength + 2 <= eeprom_store::SlotSize);
  assert(eeprom_store::ReservedStart == 111);
  assert(memory.bytes[eeprom_store::SlotSize - 1] == 0xFF);

  assert(eeprom_store::save(memory, value, 2, 1));
  assert(eeprom_store::load(memory, &loaded, &generation, &persisted, &activeSlot));
  assert(persisted && generation == 2 && activeSlot == 1);

  memory.bytes[eeprom_store::RecordLength] ^= 1;
  memory.bytes[eeprom_store::SlotSize + eeprom_store::RecordLength] ^= 1;
  assert(eeprom_store::load(memory, &loaded, &generation, &persisted));
  assert(!persisted && generation == 0);

  // keyMap 变体必须能完整存入 EEPROM 并读回（记录长度 103，双槽仍可容纳）。
  config::Config stored = config::defaults();
  stored.keyMap[0] = touchmap::PackMapping(2, 11);
  stored.keyMap[1] = touchmap::PackMapping(3, 4);
  assert(config::validate(stored));
  MemoryEeprom variant;
  assert(eeprom_store::save(variant, stored, 1, 0));
  config::Config variantLoaded = {};
  assert(eeprom_store::load(variant, &variantLoaded, &generation, &persisted, &activeSlot));
  assert(persisted && variantLoaded.keyMap[0] == stored.keyMap[0] &&
         variantLoaded.keyMap[1] == stored.keyMap[1]);

  // save() 必须把 commit 精确路由到被写的那一槽，而不是无差别提交整块区域。
  {
    TrackingEeprom tracking;
    assert(eeprom_store::save(tracking, stored, 1, 0));
    assert(tracking.commits == 1 && tracking.committedSlots[0] == 0);
    assert(eeprom_store::save(tracking, stored, 2, 1));
    assert(tracking.commits == 2 && tracking.committedSlots[1] == 1);
  }

  checkAllLegacyVectors();
  const uint8_t empty[] = {0, 0, 0, 0, 0, 0, 0};
  bool noKeys[protocol::KeyCount] = {};
  protocol::encodeLegacyGameFrame(noKeys, frame);
  assert(memcmp(frame + 1, empty, 7) == 0);
  bool keys[protocol::KeyCount] = {};
  for (uint8_t i = 0; i < protocol::KeyCount; ++i) keys[i] = true;
  protocol::encodeLegacyGameFrame(keys, frame);
  const uint8_t allPressed[] = {0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x1F, 0x0F};
  assert(memcmp(frame + 1, allPressed, 7) == 0);
  memset(keys, 0, sizeof(keys));
  keys[0] = true;
  keys[33] = true;
  protocol::encodeLegacyGameFrame(keys, frame);
  const uint8_t edgePair[] = {1, 0, 0, 0, 0, 0, 8};
  assert(memcmp(frame + 1, edgePair, 7) == 0);
  memset(keys, 0, sizeof(keys));
  keys[4] = true;
  keys[29] = true;
  protocol::encodeLegacyGameFrame(keys, frame);
  const uint8_t middlePair[] = {0x10, 0, 0, 0, 0, 0x10, 0};
  assert(memcmp(frame + 1, middlePair, 7) == 0);

  uint8_t command[protocol::LegacyCommandLength] = {};
  bool complete = false;
  protocol::LegacyCommandParser legacyParser;
  const uint8_t legacyInput[] = {'{', 'x', 'x', 'r', 'x', '}'};
  for (uint8_t byte : legacyInput) complete = legacyParser.feed(byte, command) || complete;
  assert(complete && command[0] == '{' && command[3] == 'r' && command[5] == '}');
  complete = false;
  const uint8_t malformedInput[] = {'{', 'x', 'x', 'r', 'x', 'q', '}'};
  for (uint8_t byte : malformedInput) complete = legacyParser.feed(byte, command) || complete;
  assert(!complete);

  // [PROTO-P0-6] FrameParser remaining >= 8 自同步（修复 expectedLength_==0 黑洞与内嵌完整帧恢复）。
  {
    uint8_t validVersion[16] = {};
    uint16_t validVersionLen = 0;
    assert(protocol::encodeFrame(protocol::TypeVersion, 0x2211, nullptr, 0,
                                 validVersion, sizeof(validVersion), &validVersionLen));
    assert(validVersionLen == 10);

    // Case 1: remaining == 8（截断的 2 字节帧头 AA 55 后紧跟合法 10B 帧，第 10 字节触发 BadVersion/BadCrc 时后缀恰有 8 字节）
    protocol::FrameParser resyncParser;
    protocol::Frame out = {};
    // 构造一个 10B 坏 CRC 帧，其 bytes[2..9] 恰为 validVersion 的前 8 字节（即 remaining == 8！）
    // 先用一个 12B 帧（payloadLen=2）：AA 55 12 30 01 00 02 00 [validVersion[0..3]] -> 12 字节 BadCrc，后缀只有 4B；
    // 要得到 remaining == 8 与 remaining == 9，直接发截断的 10B 帧（前 2B 为 AA 55 12 01...）：
    // 外层帧声明 payloadLen=8（总长 18B），在 offset 10..17 放入 validVersion[0..7]（remaining == 8）！
    uint8_t outerWith8[18] = {protocol::Sync0, protocol::Sync1, protocol::Version,
                              protocol::TypeStreamStart, 0x01, 0x00, 8, 0};
    memcpy(outerWith8 + 10, validVersion, 8);  // bytes[10..17] = validVersion[0..7], BadCrc fires at byte 17 -> remaining == 8!
    for (uint16_t i = 0; i < sizeof(outerWith8); ++i) {
      const protocol::FrameResult r = resyncParser.feed(outerWith8[i], 100, &out);
      if (i + 1 < sizeof(outerWith8)) assert(r == protocol::FrameResult::None);
      else assert(r == protocol::FrameResult::BadCrc);
    }
    while (resyncParser.hasPending()) {
      assert(resyncParser.pollPending(100, &out) == protocol::FrameResult::None);
    }
    assert(resyncParser.feed(validVersion[8], 101, &out) == protocol::FrameResult::None);
    assert(resyncParser.feed(validVersion[9], 101, &out) == protocol::FrameResult::Complete);
    assert(out.type == protocol::TypeVersion && out.sequence == 0x2211);

    // Case 2: remaining == 9（比如损坏的 99B SET_CFG 帧在末尾前 9 字节处嵌有 AA 55 ...）
    uint8_t outerWith9[19] = {protocol::Sync0, protocol::Sync1, protocol::Version,
                              protocol::TypeStreamStart, 0x02, 0x00, 9, 0};
    memcpy(outerWith9 + 10, validVersion, 9);  // remaining == 9 (> 8!)
    resyncParser.reset();
    for (uint16_t i = 0; i < sizeof(outerWith9); ++i) {
      const protocol::FrameResult r = resyncParser.feed(outerWith9[i], 200, &out);
      if (i + 1 == sizeof(outerWith9)) assert(r == protocol::FrameResult::BadCrc);
    }
    while (resyncParser.hasPending()) {
      assert(resyncParser.pollPending(200, &out) == protocol::FrameResult::None);
    }
    assert(resyncParser.feed(validVersion[9], 201, &out) == protocol::FrameResult::Complete);
    assert(out.type == protocol::TypeVersion && out.sequence == 0x2211);

    // Case 3: remaining >= 10 —— 外层损坏帧内部已完整包含一帧 10B GET_CFG + 下一帧的前 8 字节！
    uint8_t validGetCfg[16] = {};
    uint16_t validGetCfgLen = 0;
    assert(protocol::encodeFrame(protocol::TypeGetConfig, 0x55AA, nullptr, 0,
                                 validGetCfg, sizeof(validGetCfg), &validGetCfgLen));
    uint8_t outerWithComplete[28] = {protocol::Sync0, protocol::Sync1, protocol::Version,
                                     protocol::TypeSetConfig, 0x03, 0x00, 18, 0};
    memcpy(outerWithComplete + 8, validGetCfg, 10);
    memcpy(outerWithComplete + 18, validVersion, 10);
    resyncParser.reset();
    for (uint16_t i = 0; i < sizeof(outerWithComplete); ++i) {
      const protocol::FrameResult r = resyncParser.feed(outerWithComplete[i], 300, &out);
      if (i + 1 == sizeof(outerWithComplete)) assert(r == protocol::FrameResult::BadCrc);
    }
    // 无需再从串口收到任何新字节，pollPending 即可依次吐出内嵌的两帧完整合法请求！
    assert(resyncParser.hasPending());
    uint8_t recovered = 0;
    while (resyncParser.hasPending()) {
      const protocol::FrameResult result = resyncParser.pollPending(300, &out);
      if (result == protocol::FrameResult::Complete) {
        if (recovered == 0) assert(out.type == protocol::TypeGetConfig && out.sequence == 0x55AA);
        else if (recovered == 1) assert(out.type == protocol::TypeVersion && out.sequence == 0x2211);
        ++recovered;
      } else {
        assert(result == protocol::FrameResult::None);
      }
    }
    assert(recovered == 2);
  }

  // [PROTO-P0-6] LegacyCommandParser 与 GAME 模式双解析器协同（{LAk\xAA}、{LAk\x7B}、粘连恢复、帧隔离）。
  {
    protocol::LegacyCommandParser lp;
    uint8_t cmd[protocol::LegacyCommandLength] = {};

    // 1. 数据字节含 0x7B ('{')：如 Sinmai {LAk\x7B} 不得被误重置。
    const uint8_t lak7B[] = {'{', 'L', 'A', 'k', 0x7B, '}'};
    bool got7B = false;
    for (uint8_t b : lak7B) {
      if (lp.feed(b, cmd)) got7B = true;
    }
    assert(got7B && cmd[1] == 'L' && cmd[2] == 'A' && cmd[3] == 'k' && cmd[4] == 0x7B && cmd[5] == '}');

    // 2. 第 6 字节非 '}' 时的滑动窗口恢复：前置残包 "{gh" 后紧跟 "{xxAx}"，以及双括号 "{{xxEx}"。
    lp.reset();
    const uint8_t glued[] = {'{', 'g', 'h', '{', 'x', 'x', 'A', 'x', '}'};
    bool gotGlued = false;
    for (uint8_t b : glued) {
      if (lp.feed(b, cmd)) gotGlued = true;
    }
    assert(gotGlued && cmd[3] == 'A');

    lp.reset();
    const uint8_t doubleBrace[] = {'{', '{', 'x', 'x', 'E', 'x', '}'};
    bool gotDouble = false;
    for (uint8_t b : doubleBrace) {
      if (lp.feed(b, cmd)) gotDouble = true;
    }
    assert(gotDouble && cmd[3] == 'E');

    // 3. 模式切换 reset() 清除半包，防止跨会话污染。
    lp.reset();
    assert(!lp.feed('{', cmd) && !lp.feed('x', cmd) && !lp.feed('x', cmd) && lp.length() == 3);
    lp.reset();
    assert(lp.length() == 0);
    assert(!lp.feed('A', cmd) && !lp.feed('x', cmd) && !lp.feed('}', cmd));

    // 4. GAME 模式双解析器路径验证：{LAk\xAA}、{\xAA\x55k\x10}、\xAA\x55{xxAx} 及合法新协议帧隔离。
    protocol::FrameParser fp;
    lp.reset();
    uint8_t legacyHits = 0;
    uint8_t lastLegacy[protocol::LegacyCommandLength] = {};
    uint8_t frameHits = 0;
    auto feedGameStream = [&](const uint8_t* bytes, uint16_t count, uint32_t nowMs) {
      auto drainRejected = [&]() {
        uint8_t rb = 0;
        while (fp.popRejected(&rb)) {
          if (lp.feed(rb, lastLegacy)) ++legacyHits;
        }
      };
      for (uint16_t i = 0; i < count; ++i) {
        protocol::Frame f = {};
        if (fp.feed(bytes[i], nowMs, &f) == protocol::FrameResult::Complete) ++frameHits;
        drainRejected();
        while (fp.hasPending()) {
          if (fp.pollPending(nowMs, &f) == protocol::FrameResult::Complete) ++frameHits;
          drainRejected();
        }
      }
    };

    const uint8_t lakAA[] = {'{', 'L', 'A', 'k', 0xAA, '}'};
    feedGameStream(lakAA, sizeof(lakAA), 10);
    assert(legacyHits == 1 && frameHits == 0);
    assert(lastLegacy[3] == 'k' && lastLegacy[4] == 0xAA && lastLegacy[5] == '}');

    const uint8_t syncInsideLegacy[] = {'{', 0xAA, 0x55, 'k', 0x10, '}'};
    // 匹配帧头后超时丢弃帧字节，不回放给 legacy 解析器。
    fp.expire(300);
    {
      uint8_t rb = 0;
      while (fp.popRejected(&rb)) {
        if (lp.feed(rb, lastLegacy)) ++legacyHits;
      }
    }
    feedGameStream(syncInsideLegacy, sizeof(syncInsideLegacy), 310);
    fp.expire(600);
    {
      uint8_t rb = 0;
      while (fp.popRejected(&rb)) {
        if (lp.feed(rb, lastLegacy)) ++legacyHits;
      }
    }
    assert(legacyHits == 1);

    // 已识别 AA 55 后，坏帧内容不能回放为 legacy 命令。
    const uint8_t straySyncBeforeStat[] = {0xAA, 0x55, '{', 'x', 'x', 'A', 'x', '}'};
    feedGameStream(straySyncBeforeStat, sizeof(straySyncBeforeStat), 700);
    assert(legacyHits == 1);

    // 合法新协议帧 payload 内含 "{xxEx}" 字节串时，绝不能泄露进 LegacyCommandParser！
    config::Config trickyCfg = config::defaults();
    uint8_t trickyBlob[config::BlobLength] = {};
    assert(config::serialize(trickyCfg, trickyBlob, sizeof(trickyBlob)));
    uint8_t validSetFrame[protocol::MaxFrameLength] = {};
    uint16_t validSetLen = 0;
    // 用任意合法帧（或带 "{xxEx}" 偏移量的 SET_CFG）验证 0 字节泄漏：
    trickyCfg.electrodeOffsets[0] = static_cast<int8_t>('{');
    trickyCfg.electrodeOffsets[1] = static_cast<int8_t>('x');
    trickyCfg.electrodeOffsets[2] = static_cast<int8_t>('x');
    trickyCfg.electrodeOffsets[3] = static_cast<int8_t>('E');
    trickyCfg.electrodeOffsets[4] = static_cast<int8_t>('x');
    trickyCfg.electrodeOffsets[5] = static_cast<int8_t>('}');
    assert(config::serialize(trickyCfg, trickyBlob, sizeof(trickyBlob)));
    assert(protocol::encodeFrame(protocol::TypeSetConfig, 9, trickyBlob, sizeof(trickyBlob),
                                 validSetFrame, sizeof(validSetFrame), &validSetLen));
    feedGameStream(validSetFrame, validSetLen, 800);
    assert(frameHits == 1 && legacyHits == 1);
  }

  // [FW-P0-2 & FW-P0-5a] MPR121 OVCF/ECR 自愈、1-3 帧去抖、多板降级、chip_status bit3、filtered>1023 拒绝与 ExRTH>=1 钳位。
  {
    // 1. ExRTH >= 1 钳位（当 ExTTH >= 2 时保证 1 <= ExRTH < ExTTH）
    uint8_t hwT = 0, hwR = 0;
    for (uint16_t delta = 1; delta <= 4; ++delta)
      assert(mpr121_validation::toHardwareThresholds(delta, 4, &hwT, &hwR) && hwT == 2 && hwR == 1);
    assert(mpr121_validation::toHardwareThresholds(5, 4, &hwT, &hwR) && hwT == 2 && hwR == 1);
    assert(mpr121_validation::toHardwareThresholds(5, 8, &hwT, &hwR) && hwT == 2 && hwR == 1);
    assert(mpr121_validation::toHardwareThresholds(8, 1, &hwT, &hwR) && hwT == 2 && hwR == 1);
    assert(mpr121_validation::toHardwareThresholds(20, 4, &hwT, &hwR) && hwT == 5 && hwR == 4);

    // 2. 多板降级启动 + ECR 轮询自愈 + 热插拔重探测
    Mpr121Hardware mpr;
    mpr.setHostBoardPresent(3, false);  // Board 3 离线
    assert(mpr.begin());                // >=1 块板就绪即返回 true
    assert(mpr.anyInitialized() && !mpr.allOnline() && !mpr.allInitialized());
    assert(mpr.boardOnline(0) && mpr.boardOnline(1) && mpr.boardOnline(2) && !mpr.boardOnline(3));
    assert(mpr.hostRegister(0, 0x2D) == 0x0E);  // NCLR == 0x0E 硬件不变量
    assert((mpr.hostRegister(0, 0x5D) >> 5) == mpr121_validation::ChargeDischargeTime);  // CDT == 1
    assert(mpr.hostRegister(0, 0x5E) == 0x8C);

    config::Config cfg = config::defaults();
    cfg.boards[0].baseThreshold = 5;
    cfg.electrodeOffsets[7] = 0;  // Board 0 ch 0 -> delta=5 -> ExTTH=2, ExRTH=1
    assert(mpr.startAll(cfg));    // 3 块板在线时 startAll 返回 true（允许降级进入 GAME / STREAMING）
    assert(mpr.hostRegister(0, 0x41) == 2 && mpr.hostRegister(0, 0x42) == 1);
    assert((mpr.hostRegister(0, 0x5D) >> 5) == mpr121_validation::ChargeDischargeTime);

    // 模拟 Board 1 遭受 ESD 掉电复位（ECR 变回 0x00），轮询 pollHealth 自动单板自愈
    mpr.setHostRegister(1, 0x5E, 0x00);
    mpr.pollHealth(1000);  // cursor 0 (Board 0)
    mpr.pollHealth(1250);  // cursor 1 (Board 1) -> 检测 ecr != 0x8C 并自愈！
    assert(mpr.hostRegister(1, 0x5E) == 0x8C && mpr.boardInitialized(1));

    // Board 3 重新插回，pollHealth 退避重探测上线
    mpr.setHostBoardPresent(3, true);
    mpr.pollHealth(1500);  // cursor 2
    mpr.pollHealth(1750);  // cursor 3 -> Board 3 自动恢复上线并写入 lastConfig_！
    assert(mpr.allOnline() && mpr.allInitialized());
    assert(mpr.hostRegister(3, 0x5E) == 0x8C);

    // 3. OVCF (0x8000) 检测、清标志、单板重初始化与 0x0FFF 掩码
    const uint16_t errorsBeforeOvcf = mpr.i2cErrors();
    mpr.setHostRegister(2, 0x5E, 0x00);          // OVCF 锁死停机态
    mpr.setHostTouchStatusRaw(2, 0x8005U);       // bit15=OVCF, ch0 & ch2 按下
    assert(mpr.touched(2) == 0);
    assert(mpr.i2cErrors() == errorsBeforeOvcf + 1);
    assert(mpr.hostRegister(2, 0x5E) == 0x8C);   // 已自动重跑 configureHardware + applyBoardConfig
    mpr.setHostTouchStatusRaw(2, 0x8005U);
    uint16_t invalidTouch = 123;
    assert(!mpr.readTouchStatus(2, &invalidTouch));

    // 4. touched() 瞬时 I2C 失败去抖：1-3 次保持，>=4 次归零
    mpr.setHostTouchStatusRaw(0, 0x0012U);
    assert(mpr.touched(0) == 0x0012U);
    mpr.injectHostI2cFailures(0, 3);
    assert(mpr.touched(0) == 0x0012U);  // failure 1 -> hold
    assert(mpr.touched(0) == 0x0012U);  // failure 2 -> hold
    assert(mpr.touched(0) == 0x0012U);  // failure 3 -> hold
    assert(mpr.touched(0) == 0x0012U);  // 恢复成功，重置连续计数
    mpr.injectHostI2cFailures(0, 4);
    assert(mpr.touched(0) == 0x0012U);  // failure 1
    assert(mpr.touched(0) == 0x0012U);  // failure 2
    assert(mpr.touched(0) == 0x0012U);  // failure 3
    assert(mpr.touched(0) == 0x0000U);  // failure 4 -> 强制归零防断线卡键！

    // 5. snapshot() / snapshotPartial() 当帧上报 chip_status bit3 (0x08) 且拒绝 filtered > 1023
    for (uint8_t b = 0; b < touchmap::BoardCount; ++b) {
      for (uint8_t ch = 0; ch < 12; ++ch) mpr.setHostSample(b, ch, 500, 720);
    }
    uint16_t snapF[touchmap::ChannelCount] = {};
    uint16_t snapB[touchmap::ChannelCount] = {};
    uint8_t snapS[touchmap::BoardCount] = {};
    mpr.snapshot(snapF, snapB, snapS);  // 先清掉历史错误标志

    // 注入 filtered > 1023（I2C 位翻转伪值 1500）在 Board 1 ch 3
    mpr.setHostSample(1, 3, 1500, 720);
    const uint16_t errBeforeCorrupt = mpr.i2cErrors();
    mpr.snapshot(snapF, snapB, snapS);
    assert(snapF[1 * 12 + 3] == 0);               // 越界值被拒绝归零
    assert((snapS[1] & 0x08) == 0x08);            // 当帧即置位 bit3（不再被提前清零！）
    assert(mpr.i2cErrors() == errBeforeCorrupt + 1);

    // 修复为正常值后下一帧 bit3 清零；再对 snapshotPartial 测试 baseline 读失败当帧置 bit3
    mpr.setHostSample(1, 3, 500, 720);
    mpr.snapshot(snapF, snapB, snapS);
    assert((snapS[1] & 0x08) == 0);

    const bool allBoardsEnabled[touchmap::BoardCount] = {true, true, true, true};
    mpr.setHostSample(2, 5, 2047, 720);
    mpr.snapshotPartial(snapF, snapB, snapS, true, true, allBoardsEnabled);
    assert(snapF[2 * 12 + 5] == 0 && snapB[2 * 12 + 5] == 0 && (snapS[2] & 0x08) == 0x08);
    mpr.setHostSample(2, 5, 500, 720);
    mpr.snapshotPartial(snapF, snapB, snapS, true, true, allBoardsEnabled);
    assert((snapS[2] & 0x08) == 0);
  }
  {
    Mpr121Hardware mpr;
    const config::Config oldConfig = config::defaults();
    assert(mpr.begin() && mpr.startAll(oldConfig));
    const uint8_t oldThreshold = mpr.hostRegister(0, 0x41);
    const uint8_t oldThreshold1 = mpr.hostRegister(1, 0x41);
    const uint8_t oldThreshold3 = mpr.hostRegister(3, 0x41);
    config::Config changed = oldConfig;
    for (uint8_t board = 0; board < touchmap::BoardCount; ++board)
      changed.boards[board].baseThreshold = 40;
    mpr.failHostRegisterAccess(1, 0x41, true, 2);
    assert(!mpr.applyConfig(changed));
    assert(mpr.hostRegister(0, 0x41) == oldThreshold);
    assert(!mpr.boardInitialized(1));
    mpr.setHostSample(1, 0, 500, 720);
    mpr.setHostTouchStatusRaw(1, 1);
    uint16_t f = 0, b = 0, touch = 0;
    assert(!mpr.readSignal(1, 0, &f, &b));
    assert(!mpr.readTouchStatus(1, &touch) && mpr.touched(1) == 0);
    assert(mpr.filtered(1, 0) == 0 && mpr.baseline(1, 0) == 0);
    mpr.pollHealth(0);
    mpr.pollHealth(250);
    assert(mpr.boardInitialized(1));
    assert(mpr.hostRegister(1, 0x41) == oldThreshold1);

    mpr.setHostBoardPresent(3, false);
    assert(!mpr.applyConfig(changed));
    assert(mpr.hostRegister(0, 0x41) == oldThreshold);
    mpr.setHostBoardPresent(3, true);
    mpr.pollHealth(500);
    mpr.pollHealth(750);
    assert(mpr.boardInitialized(3));
    assert(mpr.hostRegister(3, 0x41) == oldThreshold3);

    mpr.setHostRegister(0, 0x7B, 0);
    mpr.setHostRegister(0, 0x2D, 0);
    mpr.setHostRegister(0, 0x5E, 0);
    assert(mpr.startAll(oldConfig));
    assert(mpr.hostRegister(0, 0x7B) == 0x0B && mpr.hostRegister(0, 0x2D) == 0x0E);

    uint16_t fs[touchmap::ChannelCount] = {}, bs[touchmap::ChannelCount] = {};
    uint8_t status[touchmap::BoardCount] = {};
    const bool all[touchmap::BoardCount] = {true, true, true, true};
    mpr.recordI2cError(0);
    const uint16_t errors = mpr.i2cErrors();
    mpr.clearI2cErrorSnapshot();
    mpr.snapshotPartial(fs, bs, status, true, true, all);
    assert(mpr.i2cErrors() == errors && !(status[0] & 8));
    mpr.setHostSample(0, 0, 500, 720);
    mpr.failHostRegisterAccess(0, 0x1E, false, 1);
    mpr.snapshotPartial(fs, bs, status, true, true, all);
    assert(fs[0] == 0 && bs[0] == 0 && (status[0] & 8));
    mpr.failHostRegisterAccess(0, 0x04, false, 1);
    mpr.snapshotPartial(fs, bs, status, true, true, all);
    assert(fs[0] == 0 && bs[0] == 0 && (status[0] & 8));
    mpr.failHostRegisterAccess(0, 0x04, false, 1);
    mpr.snapshotPartial(fs, bs, status, true, false, all);
    assert(fs[0] == 0 && bs[0] == 0 && (status[0] & 8));
    mpr.failHostRegisterAccess(0, 0x04, false, 1);
    mpr.snapshotPartial(fs, bs, status, false, true, all);
    assert(bs[0] == 720 && fs[0] == 0);
    mpr.failHostRegisterAccess(0, 0x04, false, 0);

    const bool mask[touchmap::BoardCount] = {false, true, true, true};
    mpr.setHostRegister(0, 0x5E, 0);
    mpr.pollHealth(1000, mask);
    assert(mpr.hostRegister(0, 0x5E) == 0);
    mpr.pollHealth(1250);
    mpr.pollHealth(1500);
    mpr.pollHealth(1750);
    mpr.pollHealth(2000);
    assert(mpr.hostRegister(0, 0x5E) == 0x8C);
  }

  // [FW-P0-5a] compensation.cpp:60 释放平台死区修复（releaseFloor <= floor < original 时也能正常学习解卡）。
  {
    config::Config cfg = config::defaults();
    const uint8_t key = 33;
    const uint8_t board = touchmap::UnpackBoard(cfg.keyMap[key]);
    cfg.boards[board].baseThreshold = 28;  // original = 28, hardwareRelease = 6 -> releaseFloor = 24
    cfg.electrodeOffsets[key] = 0;
    cfg.compensationMode = 2;
    cfg.compensationKeys[4] = 2;
    uint32_t now = 0;
    Compensation detector;
    auto feed = [&](int drop, int duration, bool hw = true) {
      for (int i = 0; i < duration; i += 8) {
        now += 8;
        detector.observe(key, now, hw, static_cast<uint16_t>(720 - drop), 720, true, cfg);
      }
    };
    // 按键卡在 drop=25（高于硬件释放阈值 24 所以 hw=true，但低于原触发阈值 28 —— 旧代码 floor>=original 永远不触发）
    feed(25, 1200, true);
    assert(detector.threshold(key) == 0);
    feed(72, 16); feed(64, 8); feed(25, 440);
    feed(72, 16); feed(64, 8); feed(25, 440);
    assert(detector.threshold(key) == 10);  // learned candidate = 40 (/4 = 10) > original(28)
    assert(!detector.output(key, true, cfg));  // 已成功解卡松开！
    feed(24, 640, false);                      // 回到 releaseFloor(24) 及以下持续 600ms 恢复原阈值
    assert(detector.threshold(key) == 0);
  }

  puts("firmware host checks passed");
  return 0;
}
