#pragma once

#include <stdint.h>

namespace protocol {

constexpr uint8_t Sync0 = 0xAA;
constexpr uint8_t Sync1 = 0x55;
constexpr uint8_t Version = 0x12;
constexpr uint16_t MaxPayload = 256;
constexpr uint16_t MaxFrameLength = 266;
constexpr uint32_t FrameTimeoutMs = 250;
constexpr uint8_t LegacyFrameLength = 9;
constexpr uint8_t LegacyCommandLength = 6;
constexpr uint8_t KeyCount = 34;

constexpr uint8_t TypeVersion = 0x01;
constexpr uint8_t TypeEnterConfig = 0x02;
constexpr uint8_t TypeExitConfig = 0x03;
constexpr uint8_t TypeGetConfig = 0x10;
constexpr uint8_t TypeSetConfig = 0x11;
constexpr uint8_t TypeSaveConfig = 0x12;
constexpr uint8_t TypeApplyConfig = 0x13;
constexpr uint8_t TypeCalibrate = 0x20;
constexpr uint8_t TypeCalibrationDone = 0x21;
constexpr uint8_t TypeStreamStart = 0x30;
constexpr uint8_t TypeStreamStop = 0x31;
constexpr uint8_t TypeError = 0x7F;
constexpr uint8_t TypeAck = 0x80;
constexpr uint8_t TypeDebugFrame = 0x90;
constexpr uint8_t TypeDebugFrameMasked = 0x91;  // 掩码录制帧（协议 1.3）：负载按 field_mask 可变长

constexpr uint8_t StatusOk = 0x00;
constexpr uint8_t StatusBadFrame = 0x01;
constexpr uint8_t StatusUnknownType = 0x02;
constexpr uint8_t StatusBadLength = 0x03;
constexpr uint8_t StatusInvalidValue = 0x04;
constexpr uint8_t StatusIllegalState = 0x05;
constexpr uint8_t StatusBusy = 0x06;
constexpr uint8_t StatusSequenceConflict = 0x07;
constexpr uint8_t StatusAlreadyConfigured = 0x08;
constexpr uint8_t StatusHardware = 0x09;
constexpr uint8_t StatusStorage = 0x0A;
constexpr uint8_t StatusTimeout = 0x0B;

constexpr uint8_t LegacyReset = 0x45;
constexpr uint8_t LegacyHalt = 0x4C;
constexpr uint8_t LegacyStart = 0x41;
constexpr uint8_t LegacyRatio = 0x72;
constexpr uint8_t LegacySensitivity = 0x6B;

static_assert(MaxFrameLength == MaxPayload + 10, "frame bound must include fixed header and CRC");

enum class FrameResult : uint8_t {
  None,
  Complete,
  BadVersion,
  BadLength,
  BadCrc,
};

struct Frame {
  uint8_t version;
  uint8_t type;
  uint16_t sequence;
  uint16_t length;
  uint8_t payload[MaxPayload];
};

bool isSupportedVersion(uint8_t version);
bool isKnownRequestType(uint8_t type);
bool validPayloadLength(uint8_t type, uint16_t length);

class FrameParser {
 public:
  void reset();
  FrameResult feed(uint8_t byte, uint32_t nowMs, Frame* output);
  // 当一次错误帧内部已内嵌另一帧的完整尾字节时，hasPending() 为 true，调用 pollPending() 逐帧取出。
  bool hasPending() const { return replayHead_ < replayEnd_; }
  FrameResult pollPending(uint32_t nowMs, Frame* output);
  // Expire an incomplete candidate; only an unmatched sync prefix is legacy data.
  void expire(uint32_t nowMs);
  bool active() const { return active_; }
  // Bytes not belonging to a confirmed framed candidate, in arrival order.
  bool popRejected(uint8_t* byte);
  void clearRejected();

 private:
  static constexpr uint16_t ReplayCapacity = MaxFrameLength * 2;
  static constexpr uint16_t RejectedCapacity = MaxFrameLength * 2;

  void resetCandidate();
  void pushRejected(uint8_t byte);
  void resyncFromError(uint16_t failedLength, uint32_t nowMs);
  FrameResult stepOne(uint8_t byte, uint32_t nowMs, Frame* output);

  uint8_t buffer_[MaxFrameLength] = {};
  uint16_t length_ = 0;
  uint16_t expectedLength_ = 0;
  uint32_t lastByteMs_ = 0;
  bool active_ = false;
  bool replaying_ = false;
  bool candidateReplayed_ = false;

  uint8_t replay_[ReplayCapacity] = {};
  uint16_t replayHead_ = 0;
  uint16_t replayEnd_ = 0;

  uint8_t rejected_[RejectedCapacity] = {};
  uint16_t rejectedHead_ = 0;
  uint16_t rejectedCount_ = 0;
};

// 可重置的游戏模式 6 字节指令解析器（{xxOx}）：
// 仅在 length==0 时识别起始 '{'，使数据位含 0x7B（如 {LAk\x7B}）不会误重置；
// 若第 6 字节不是 '}'，通过滑动窗口保留其内部最早的 '{' 后缀实现自同步。
class LegacyCommandParser {
 public:
  void reset();
  bool feed(uint8_t byte, uint8_t command[LegacyCommandLength]);
  uint8_t length() const { return length_; }

 private:
  uint8_t buffer_[LegacyCommandLength] = {};
  uint8_t length_ = 0;
};

uint16_t crc16Ccitt(const uint8_t* data, uint16_t length);
bool encodeFrame(uint8_t type, uint16_t sequence, const uint8_t* payload,
                 uint16_t payloadLength, uint8_t* output,
                 uint16_t outputCapacity, uint16_t* outputLength);
FrameResult decodeFrame(const uint8_t* input, uint16_t inputLength, Frame* output);

uint64_t packKeyBits(const bool* keys);
void encodeLegacyGameFrame(const bool* keys, uint8_t output[LegacyFrameLength]);

}  // namespace protocol
