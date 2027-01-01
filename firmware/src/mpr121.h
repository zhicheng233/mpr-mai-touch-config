#pragma once

#include <stdint.h>

#include "touchmap.h"
#include "config.h"

namespace mpr121_validation {
constexpr uint16_t SoftwareHysteresis = 4;
constexpr uint16_t DefaultCalibrationWindowMs = 1000;
constexpr uint16_t MaxStreamRateHz = 100;
constexpr uint16_t HardwareThresholdScale = 4;
constexpr uint16_t MaxHardwareSoftwareDelta = 255 * HardwareThresholdScale;
// CONFIG2 的 CDT 位（bit 7..5）。参考固件用 1，即 2^(CDT-2)=0.5µs。
// 这是 applyConfig 每次重写 SFI/ESI 时必须原样保留的部分，不能跟着一起清零。
constexpr uint8_t ChargeDischargeTime = 1;
// CONFIG2 的 SFI（bit 4..3）与 ESI（bit 2..0）默认值，对应参考固件
// SECOND_FILTER_ITERATIONS=2（10 个采样）与 ELECTRODE_SAMPLE_INTERVAL=0（1ms）。
constexpr uint8_t DefaultSfi = 2;
constexpr uint8_t DefaultEsi = 0;
// 软复位后 CONFIG2（0x5D）的芯片上电默认值，用于验证 MPR121 在线且复位成功。
constexpr uint8_t DefaultConfig2AfterReset = 0x24;
// 运行态 ECR（0x5E）期望值：CL=10（基线跟踪 + 首值装载）+ 12 电极全开。
constexpr uint8_t RunningEcr = 0x8C;
// TOUCHSTATUS 高字节 bit 7（16 位值 bit 15）：过流保护标志 OVCF。
constexpr uint16_t TouchOverCurrentFlag = 0x8000U;
constexpr uint16_t TouchChannelMask = 0x0FFFU;
// touched() 瞬时 I2C 失败去抖：连续 1..3 次失败保持上一帧按键，>=4 次归零防卡死。
constexpr uint8_t MaxTouchDeglitchFailures = 3;
// ECR 轮询自愈间隔（每 250 ms 轮询 1 块板，4 块板 1 s 一轮）。
constexpr uint32_t HealthPollIntervalMs = 250;

// MPR121 thresholds are 8-bit while software decisions use 10-bit counts.
// Quantize upward against the baseline's four-count hardware resolution and
// reject deltas that cannot be represented instead of saturating them.
inline bool toHardwareThreshold(uint16_t softwareDelta, uint8_t* hardwareThreshold) {
  if (hardwareThreshold == nullptr || softwareDelta > MaxHardwareSoftwareDelta) return false;
  *hardwareThreshold = static_cast<uint8_t>(
      (softwareDelta + HardwareThresholdScale - 1) / HardwareThresholdScale);
  return true;
}

// 安全钳位硬件释放阈值 ExRTH：当 ExTTH >= 2 时保证 1 <= ExRTH < ExTTH，
// 避免 ExRTH=0（需要 Filtered > Baseline 才能释放）导致按键锁死。
inline uint8_t clampHardwareRelease(uint8_t hardwareDelta, uint8_t hardwareRelease) {
  if (hardwareDelta < 2) return 0;
  if (hardwareRelease < 1) return 1;
  if (hardwareRelease >= hardwareDelta) return static_cast<uint8_t>(hardwareDelta - 1);
  return hardwareRelease;
}

inline bool toHardwareThresholds(uint16_t softwareDelta, uint16_t hysteresis,
                                 uint8_t* hardwareTouch, uint8_t* hardwareRelease) {
  if (hardwareTouch == nullptr || hardwareRelease == nullptr) return false;
  uint8_t rawTouch = 0;
  uint8_t rawRelease = 0;
  if (!toHardwareThreshold(softwareDelta, &rawTouch)) return false;
  const uint16_t releaseCounts = config::releaseDelta(softwareDelta, hysteresis);
  if (!toHardwareThreshold(releaseCounts, &rawRelease)) return false;
  *hardwareTouch = rawTouch < 2 ? 2 : rawTouch;
  *hardwareRelease = clampHardwareRelease(*hardwareTouch, rawRelease);
  return true;
}
}  // namespace mpr121_validation

class Mpr121Hardware {
 public:
  Mpr121Hardware();
  bool begin();
  void resetAll();
  void haltAll();
  bool startAll(const config::Config& value);
  bool applyConfig(const config::Config& value);
  uint16_t filtered(uint8_t board, uint8_t channel) const;
  uint16_t baseline(uint8_t board, uint8_t channel) const;
  // 读 MPR121 硬件触摸状态寄存器（TOUCHSTATUS，0x00-0x01），返回 12 位（每 bit 一通道）。
  // 自带 OVCF 过流自愈与 1-3 帧瞬时 I2C 失败去抖（>=4 次连续失败强制归零）。
  uint16_t touched(uint8_t board);
  bool readSignal(uint8_t board, uint8_t channel, uint16_t* filteredValue, uint16_t* baselineValue);
  bool readTouchStatus(uint8_t board, uint16_t* touchedValue);
  // 后台每 250 ms 轮询一块板卡的 ECR(0x5E) 或重探测离线板卡，ESD 掉电复位后自动单板自愈。
  void pollHealth(uint32_t nowMs, const bool* boardEnabled = nullptr);
  void snapshot(uint16_t filteredValues[touchmap::ChannelCount],
                uint16_t baselineValues[touchmap::ChannelCount],
                uint8_t status[touchmap::BoardCount]);
  // 按需快照：不读的字段置零、整板被掩码时跳过该板全部 I2C 事务（录制掩码模式省 I2C 的关键路径）。
  // wantFiltered/wantBaseline 控制两组突发读；boardEnabled[board] 为 false 的板连 TOUCHSTATUS 之外的一切都不读。
  // status 仍填充 online/initialized 位（无需 I2C），baseline 有效位（bit2）仅在确实读了 baseline 且成功时置位。
  void snapshotPartial(uint16_t filteredValues[touchmap::ChannelCount],
                       uint16_t baselineValues[touchmap::ChannelCount],
                       uint8_t status[touchmap::BoardCount],
                       bool wantFiltered, bool wantBaseline,
                       const bool* boardEnabled);
  bool boardOnline(uint8_t board) const;
  bool boardInitialized(uint8_t board) const;
  bool anyInitialized() const;
  bool allInitialized() const;
  bool allOnline() const;
  bool isHalted() const { return halted_; }
  void setHostSample(uint8_t board, uint8_t channel, uint16_t filteredValue,
                     uint16_t baselineValue);
  void recordI2cError(uint8_t board);
  void clearI2cErrorSnapshot();
  uint16_t i2cErrors() const { return i2cErrors_; }

#ifndef ARDUINO
  void setHostBoardPresent(uint8_t board, bool present);
  void injectHostI2cFailures(uint8_t board, uint8_t count);
  void setHostTouchStatusRaw(uint8_t board, uint16_t raw16);
  void setHostRegister(uint8_t board, uint8_t reg, uint8_t value);
  void failHostRegisterAccess(uint8_t board, uint8_t reg, bool write, uint8_t count);
  uint8_t hostRegister(uint8_t board, uint8_t reg) const;
#endif

 private:
  // 与参考固件 maimaiTouchControl 的 MprSetup 保持一致：开启 AUTOCONFIG 与基线跟踪。
  // 否则大尺寸 ITO 电极在固定 16µA 下充不满，filtered/baseline 趋近 0，触摸永不触发。
  bool configureHardware(uint8_t board);
  bool applyBoardConfig(uint8_t board, const config::Config& value);
  bool prepareBoard(uint8_t board);
  bool applyValidated(const config::Config& value, bool requireAll);
  bool reinitBoard(uint8_t board);
  bool readAndHealTouchStatus(uint8_t board, uint16_t* cleanBits);
  bool busWriteRegister(uint8_t board, uint8_t reg, uint8_t value);
  bool busReadRegisters(uint8_t board, uint8_t reg, uint8_t* buffer, uint8_t count) const;

  config::Config lastConfig_;
  bool online_[touchmap::BoardCount] = {};
  bool initialized_[touchmap::BoardCount] = {};
  bool halted_ = false;
  uint16_t lastTouched_[touchmap::BoardCount] = {};
  uint8_t consecutiveTouchFailures_[touchmap::BoardCount] = {};
  uint8_t healthFailures_[touchmap::BoardCount] = {};
  uint8_t healthCursor_ = 0;
  uint32_t lastHealthPollMs_ = 0;
  bool healthTimerInitialized_ = false;
  uint16_t i2cErrors_ = 0;
  bool i2cErrorSinceSnapshot_[touchmap::BoardCount] = {};

#ifndef ARDUINO
  struct HostBoardSim {
    bool present = true;
    mutable uint8_t transientFailures = 0;
    mutable uint8_t failureReg = 0;
    mutable uint8_t registerFailures = 0;
    mutable bool failWrites = false;
    uint8_t regs[0x81] = {};
  };
  HostBoardSim hostSim_[touchmap::BoardCount];
  uint8_t hostBaselineRemainder_[touchmap::ChannelCount] = {};
#endif
};
