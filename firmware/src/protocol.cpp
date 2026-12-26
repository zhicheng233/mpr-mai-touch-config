#include "protocol.h"

#include "config.h"

namespace {

uint16_t readLe16(const uint8_t* value) {
  return static_cast<uint16_t>(value[0]) |
         (static_cast<uint16_t>(value[1]) << 8);
}

void writeLe16(uint8_t* output, uint16_t value) {
  output[0] = static_cast<uint8_t>(value & 0xFF);
  output[1] = static_cast<uint8_t>(value >> 8);
}

}  // namespace

namespace protocol {

bool isSupportedVersion(uint8_t version) { return (version >> 4) == 1; }

bool isKnownRequestType(uint8_t type) {
  switch (type) {
    case TypeVersion:
    case TypeEnterConfig:
    case TypeExitConfig:
    case TypeGetConfig:
    case TypeSetConfig:
    case TypeSaveConfig:
    case TypeApplyConfig:
    case TypeCalibrate:
    case TypeStreamStart:
    case TypeStreamStop:
      // 注意：TypeDebugFrameMasked 是固件下行的事件类型，不是请求，不要登记在这里——
      // 登记后误发的 0x91 会通过合法性校验再落到未知请求分支，语义是错的。
      return true;
    default:
      return false;
  }
}

bool validPayloadLength(uint8_t type, uint16_t length) {
  switch (type) {
    case TypeVersion:
    case TypeEnterConfig:
    case TypeExitConfig:
    case TypeGetConfig:
    case TypeSaveConfig:
    case TypeApplyConfig:
    case TypeStreamStop:
      return length == 0;
    case TypeSetConfig:
      return length == config::BlobLength || length == config::LegacyBlobLength;
    case TypeCalibrate:
      return length == 3;
    case TypeStreamStart:
      return length == 2 || length == 10;  // 2 = 旧版（rate only）；10 = 掩码模式（rate + field_mask + channel_mask u48）
    case TypeDebugFrameMasked:
      return length >= 5 && length <= MaxPayload;  // mask u8 + ts u32 + 可变字段，最小 5
    default:
      return false;
  }
}

void FrameParser::resetCandidate() {
  length_ = 0;
  expectedLength_ = 0;
  active_ = false;
}

void FrameParser::reset() {
  resetCandidate();
  replayHead_ = 0;
  replayEnd_ = 0;
  clearRejected();
}

void FrameParser::pushRejected(uint8_t byte) {
  if (rejectedCount_ == RejectedCapacity) {
    rejectedHead_ = static_cast<uint16_t>((rejectedHead_ + 1) % RejectedCapacity);
    --rejectedCount_;
  }
  const uint16_t index = static_cast<uint16_t>((rejectedHead_ + rejectedCount_) % RejectedCapacity);
  rejected_[index] = byte;
  ++rejectedCount_;
}

bool FrameParser::popRejected(uint8_t* byte) {
  if (rejectedCount_ == 0 || byte == nullptr) return false;
  *byte = rejected_[rejectedHead_];
  rejectedHead_ = static_cast<uint16_t>((rejectedHead_ + 1) % RejectedCapacity);
  --rejectedCount_;
  return true;
}

void FrameParser::clearRejected() {
  rejectedHead_ = 0;
  rejectedCount_ = 0;
}

void FrameParser::expire(uint32_t nowMs) {
  if (active_ && static_cast<uint32_t>(nowMs - lastByteMs_) >= FrameTimeoutMs) {
    for (uint16_t i = 0; i < length_; ++i) pushRejected(buffer_[i]);
    resetCandidate();
  }
}

bool FrameParser::willEmitResult(uint8_t nextByte) const {
  if (!active_) return false;
  if (length_ == 1) return false;
  if (length_ >= MaxFrameLength) return true;
  if (length_ == 7) {
    if (!isSupportedVersion(buffer_[2])) return true;
    const uint16_t payloadLength =
        static_cast<uint16_t>(buffer_[6]) | (static_cast<uint16_t>(nextByte) << 8);
    return payloadLength > MaxPayload;
  }
  return expectedLength_ != 0 && static_cast<uint16_t>(length_ + 1) == expectedLength_;
}

void FrameParser::drainReplayNonEmitting(uint32_t nowMs) {
  while (replayHead_ < replayEnd_ && !willEmitResult(replay_[replayHead_])) {
    const uint8_t nextByte = replay_[replayHead_++];
    Frame ignored = {};
    stepOne(nextByte, nowMs, &ignored);
  }
  if (replayHead_ == replayEnd_) {
    replayHead_ = 0;
    replayEnd_ = 0;
  }
}

void FrameParser::resyncFromError(uint16_t failedLength, uint32_t nowMs) {
  if (failedLength == 0) {
    resetCandidate();
    return;
  }
  // 首字节 Sync0 已确认不属于合法帧，输出到 rejected 队列；将后缀 [1..failedLength-1] 逐字节重放。
  pushRejected(buffer_[0]);
  const uint16_t suffixLength = static_cast<uint16_t>(failedLength - 1);
  uint8_t suffix[MaxFrameLength] = {};
  for (uint16_t i = 0; i < suffixLength; ++i) suffix[i] = buffer_[1 + i];
  resetCandidate();

  const uint16_t existingPending = static_cast<uint16_t>(replayEnd_ - replayHead_);
  if (existingPending == 0) {
    for (uint16_t i = 0; i < suffixLength; ++i) replay_[i] = suffix[i];
    replayHead_ = 0;
    replayEnd_ = suffixLength;
  } else if (replayHead_ >= suffixLength) {
    replayHead_ = static_cast<uint16_t>(replayHead_ - suffixLength);
    for (uint16_t i = 0; i < suffixLength; ++i) replay_[replayHead_ + i] = suffix[i];
  } else {
    const uint16_t total = static_cast<uint16_t>(
        (suffixLength + existingPending <= ReplayCapacity)
            ? (suffixLength + existingPending)
            : ReplayCapacity);
    const uint16_t keepExisting =
        total > suffixLength ? static_cast<uint16_t>(total - suffixLength) : 0;
    for (uint16_t i = keepExisting; i > 0; --i) {
      replay_[suffixLength + i - 1] = replay_[replayHead_ + i - 1];
    }
    for (uint16_t i = 0; i < suffixLength && i < ReplayCapacity; ++i) replay_[i] = suffix[i];
    replayHead_ = 0;
    replayEnd_ = total;
  }

  drainReplayNonEmitting(nowMs);
}

FrameResult FrameParser::stepOne(uint8_t byte, uint32_t nowMs, Frame* output) {
  lastByteMs_ = nowMs;
  if (!active_) {
    if (byte != Sync0) {
      pushRejected(byte);
      return FrameResult::None;
    }
    buffer_[0] = byte;
    length_ = 1;
    active_ = true;
    return FrameResult::None;
  }
  if (length_ == 1 && byte != Sync1) {
    // 此前暂存的 Sync0 不是合法帧头。
    pushRejected(buffer_[0]);
    if (byte == Sync0) {
      buffer_[0] = byte;
      return FrameResult::None;
    }
    pushRejected(byte);
    resetCandidate();
    return FrameResult::None;
  }
  if (length_ >= MaxFrameLength) {
    const uint16_t failedLength = length_;
    resyncFromError(failedLength, nowMs);
    return FrameResult::BadLength;
  }
  buffer_[length_++] = byte;
  if (length_ == 8) {
    const uint16_t payloadLength = readLe16(buffer_ + 6);
    if (output != nullptr) {
      output->version = buffer_[2];
      output->type = buffer_[3];
      output->sequence = readLe16(buffer_ + 4);
      output->length = payloadLength;
    }
    if (!isSupportedVersion(buffer_[2])) {
      const uint16_t failedLength = length_;
      resyncFromError(failedLength, nowMs);
      return FrameResult::BadVersion;
    }
    if (payloadLength > MaxPayload) {
      const uint16_t failedLength = length_;
      resyncFromError(failedLength, nowMs);
      return FrameResult::BadLength;
    }
    expectedLength_ = static_cast<uint16_t>(payloadLength + 10);
  }
  if (expectedLength_ != 0 && length_ == expectedLength_) {
    const FrameResult result = decodeFrame(buffer_, length_, output);
    if (result != FrameResult::Complete && output != nullptr) {
      output->version = buffer_[2];
      output->type = buffer_[3];
      output->sequence = readLe16(buffer_ + 4);
      output->length = readLe16(buffer_ + 6);
    }
    if (result == FrameResult::Complete) {
      resetCandidate();
    } else {
      const uint16_t failedLength = length_;
      resyncFromError(failedLength, nowMs);
    }
    return result;
  }
  return FrameResult::None;
}

FrameResult FrameParser::pollPending(uint32_t nowMs, Frame* output) {
  while (replayHead_ < replayEnd_) {
    const uint8_t nextByte = replay_[replayHead_++];
    if (replayHead_ == replayEnd_) {
      replayHead_ = 0;
      replayEnd_ = 0;
    }
    const FrameResult result = stepOne(nextByte, nowMs, output);
    if (result != FrameResult::None) {
      drainReplayNonEmitting(nowMs);
      return result;
    }
  }
  return FrameResult::None;
}

FrameResult FrameParser::feed(uint8_t byte, uint32_t nowMs, Frame* output) {
  expire(nowMs);
  if (hasPending()) {
    if (replayEnd_ == ReplayCapacity && replayHead_ > 0) {
      const uint16_t remaining = static_cast<uint16_t>(replayEnd_ - replayHead_);
      for (uint16_t i = 0; i < remaining; ++i) replay_[i] = replay_[replayHead_ + i];
      replayHead_ = 0;
      replayEnd_ = remaining;
    }
    if (replayEnd_ < ReplayCapacity) {
      replay_[replayEnd_++] = byte;
    }
    return pollPending(nowMs, output);
  }
  return stepOne(byte, nowMs, output);
}

void LegacyCommandParser::reset() {
  length_ = 0;
}

bool LegacyCommandParser::feed(uint8_t byte, uint8_t command[LegacyCommandLength]) {
  if (command == nullptr) return false;
  if (length_ == 0) {
    if (byte == '{') {
      buffer_[0] = byte;
      length_ = 1;
    }
    return false;
  }

  buffer_[length_++] = byte;
  if (length_ < LegacyCommandLength) return false;

  if (buffer_[0] == '{' && buffer_[LegacyCommandLength - 1] == '}') {
    for (uint8_t i = 0; i < LegacyCommandLength; ++i) command[i] = buffer_[i];
    length_ = 0;
    return true;
  }

  // 第 6 字节不是 '}'：在 [1..5] 中滑动查找下一个起始 '{' 以恢复粘连指令。
  for (uint8_t start = 1; start < LegacyCommandLength; ++start) {
    if (buffer_[start] == '{') {
      const uint8_t remaining = static_cast<uint8_t>(LegacyCommandLength - start);
      for (uint8_t i = 0; i < remaining; ++i) buffer_[i] = buffer_[start + i];
      length_ = remaining;
      return false;
    }
  }
  length_ = 0;
  return false;
}

uint16_t crc16Ccitt(const uint8_t* data, uint16_t length) {
  uint16_t crc = 0xFFFF;
  for (uint16_t i = 0; i < length; ++i) {
    crc ^= static_cast<uint16_t>(data[i]) << 8;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                           : static_cast<uint16_t>(crc << 1);
    }
  }
  return crc;
}

bool encodeFrame(uint8_t type, uint16_t sequence, const uint8_t* payload,
                 uint16_t payloadLength, uint8_t* output,
                 uint16_t outputCapacity, uint16_t* outputLength) {
  if (output == nullptr || outputLength == nullptr || payloadLength > MaxPayload ||
      outputCapacity < static_cast<uint16_t>(payloadLength + 10) ||
      (payloadLength != 0 && payload == nullptr)) {
    return false;
  }
  output[0] = Sync0;
  output[1] = Sync1;
  output[2] = Version;
  output[3] = type;
  writeLe16(output + 4, sequence);
  writeLe16(output + 6, payloadLength);
  for (uint16_t i = 0; i < payloadLength; ++i) output[8 + i] = payload[i];
  const uint16_t crc = crc16Ccitt(output + 2, payloadLength + 6);
  writeLe16(output + 8 + payloadLength, crc);
  *outputLength = static_cast<uint16_t>(payloadLength + 10);
  return true;
}

FrameResult decodeFrame(const uint8_t* input, uint16_t inputLength, Frame* output) {
  if (input == nullptr || output == nullptr || inputLength < 10 ||
      input[0] != Sync0 || input[1] != Sync1) {
    return FrameResult::None;
  }
  if (!isSupportedVersion(input[2])) return FrameResult::BadVersion;
  const uint16_t length = readLe16(input + 6);
  if (length > MaxPayload || inputLength != static_cast<uint16_t>(length + 10)) {
    return FrameResult::BadLength;
  }
  const uint16_t expected = readLe16(input + 8 + length);
  if (crc16Ccitt(input + 2, length + 6) != expected) return FrameResult::BadCrc;
  output->version = input[2];
  output->type = input[3];
  output->sequence = readLe16(input + 4);
  output->length = length;
  for (uint16_t i = 0; i < length; ++i) output->payload[i] = input[8 + i];
  return FrameResult::Complete;
}

uint64_t packKeyBits(const bool* keys) {
  if (keys == nullptr) return 0;
  uint64_t value = 0;
  // 与参考固件 TouchSend 逐位一致：它从 i=33 倒着左移，等价于 key i 占 value 的第 i 位，
  // 也就是 A1(key 0) 落在 bit 0、E8(key 33) 落在 bit 33。写成 bit 33-i 会把整帧镜像，
  // 游戏里按 A1 收到的是 E8。
  for (uint8_t i = 0; i < KeyCount; ++i) {
    if (keys[i]) value |= 1ULL << i;
  }
  return value;
}

void encodeLegacyGameFrame(const bool* keys, uint8_t output[LegacyFrameLength]) {
  output[0] = '(';
  uint64_t value = packKeyBits(keys);
  for (uint8_t chunk = 0; chunk < 7; ++chunk) {
    output[1 + chunk] = static_cast<uint8_t>(value & 0x1F);
    value >>= 5;
  }
  output[8] = ')';
}

}  // namespace protocol
