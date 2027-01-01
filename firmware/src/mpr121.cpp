#include "mpr121.h"

#ifdef ARDUINO
#include <Arduino.h>
#include <Wire.h>
#if defined(ARDUINO_ARCH_SAMD)
#include <wiring_private.h>
#endif

namespace {

#if defined(ARDUINO_ARCH_SAMD)
#ifndef WIRE_RISE_TIME_NANOSECONDS
#define WIRE_RISE_TIME_NANOSECONDS 125UL
#endif
// 总线刻意保持 100 kHz（实测走线最长板卡的稳定上限，勿改 400 kHz）。
constexpr uint32_t kI2cClockHz = 100000UL;
// 单字节 ~500 µs 超时（100 kHz 下 9 bit 约 90 µs，留 >5x 裕量同时杜绝死锁）。
constexpr uint32_t kI2cByteTimeoutUs = 500UL;
constexpr uint32_t kI2cSyncTimeoutUs = 500UL;
constexpr uint16_t kI2cFaultStatusMask =
    SERCOM_I2CM_STATUS_BUSERR | SERCOM_I2CM_STATUS_ARBLOST |
    SERCOM_I2CM_STATUS_LOWTOUT | SERCOM_I2CM_STATUS_MEXTTOUT |
    SERCOM_I2CM_STATUS_SEXTTOUT;

// 纯开漏引脚操作（仅在 INPUT_PULLUP 与 OUTPUT LOW 间切换，严禁推挽输出 HIGH）：
// SAMD21 PORT 在 DIR=0 & PULLEN=1 时靠 OUT=1 选择上拉；切回输出低电平时必须先清 OUTCLR
// 再置 DIRSET，释放时必须先清 DIRCLR 再置 OUTSET，保证全程无任何纳秒级推挽高毛刺。
void openDrainRelease(uint32_t ulPin) {
  const EPortType port = g_APinDescription[ulPin].ulPort;
  const uint32_t pin = g_APinDescription[ulPin].ulPin;
  const uint32_t mask = 1UL << pin;
  PORT->Group[port].DIRCLR.reg = mask;
  PORT->Group[port].PINCFG[pin].reg =
      static_cast<uint8_t>(PORT_PINCFG_INEN | PORT_PINCFG_PULLEN);
  PORT->Group[port].OUTSET.reg = mask;
}

void openDrainLow(uint32_t ulPin) {
  const EPortType port = g_APinDescription[ulPin].ulPort;
  const uint32_t pin = g_APinDescription[ulPin].ulPin;
  const uint32_t mask = 1UL << pin;
  PORT->Group[port].PINCFG[pin].reg = static_cast<uint8_t>(PORT_PINCFG_INEN);
  PORT->Group[port].OUTCLR.reg = mask;
  PORT->Group[port].DIRSET.reg = mask;
}

bool readPinHigh(uint32_t ulPin) {
  const EPortType port = g_APinDescription[ulPin].ulPort;
  const uint32_t pin = g_APinDescription[ulPin].ulPin;
  return (PORT->Group[port].IN.reg & (1UL << pin)) != 0;
}

bool waitSync(uint32_t mask) {
  const uint32_t startUs = micros();
  while ((SERCOM2->I2CM.SYNCBUSY.reg & mask) != 0) {
    if (static_cast<uint32_t>(micros() - startUs) >= kI2cSyncTimeoutUs) return false;
  }
  return true;
}

bool waitGclkSync() {
  const uint32_t startUs = micros();
  while (GCLK->STATUS.bit.SYNCBUSY) {
    if (static_cast<uint32_t>(micros() - startUs) >= kI2cSyncTimeoutUs) return false;
  }
  return true;
}

bool initSercomSlowClock() {
  PM->APBAMASK.reg |= PM_APBAMASK_GCLK;
  if (!waitGclkSync()) return false;
  GCLK->GENDIV.reg = GCLK_GENDIV_ID(4) | GCLK_GENDIV_DIV(1);
  if (!waitGclkSync()) return false;
  GCLK->GENCTRL.reg = GCLK_GENCTRL_ID(4) | GCLK_GENCTRL_SRC_OSCULP32K | GCLK_GENCTRL_GENEN;
  if (!waitGclkSync()) return false;
  GCLK->CLKCTRL.reg = static_cast<uint16_t>(
      GCLK_CLKCTRL_ID_SERCOMX_SLOW | GCLK_CLKCTRL_GEN_GCLK4 | GCLK_CLKCTRL_CLKEN);
  return waitGclkSync();
}

bool configureSercom2Master100k() {
  SERCOM2->I2CM.CTRLA.bit.ENABLE = 0;
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_ENABLE)) return false;

  SERCOM2->I2CM.CTRLA.bit.SWRST = 1;
  const uint32_t resetStart = micros();
  while (SERCOM2->I2CM.CTRLA.bit.SWRST || SERCOM2->I2CM.SYNCBUSY.bit.SWRST) {
    if (static_cast<uint32_t>(micros() - resetStart) >= kI2cSyncTimeoutUs) return false;
  }

  // CTRLA 各保护位均为 Enable-Protected，必须在 ENABLE == 0 时一次性写入：
  // SDAHOLD=2（300-600 ns，抑制长线与 ADDR=SDA/SCL 板的串扰偏斜）、
  // LOWTOUTEN/SEXTTOEN/MEXTTOEN（SCL 低电平超时）、INACTOUT=3（~205 µs 自动回 IDLE）。
  SERCOM2->I2CM.CTRLA.reg =
      SERCOM_I2CM_CTRLA_MODE_I2C_MASTER |
      SERCOM_I2CM_CTRLA_SDAHOLD(2) |
      SERCOM_I2CM_CTRLA_LOWTOUTEN |
      SERCOM_I2CM_CTRLA_SEXTTOEN |
      SERCOM_I2CM_CTRLA_MEXTTOEN |
      SERCOM_I2CM_CTRLA_INACTOUT(3);

  SERCOM2->I2CM.BAUD.bit.BAUD = static_cast<uint8_t>(
      SystemCoreClock / (2UL * kI2cClockHz) - 5UL -
      (((SystemCoreClock / 1000000UL) * WIRE_RISE_TIME_NANOSECONDS) / (2UL * 1000UL)));

  pinPeripheral(PIN_WIRE_SDA, PIO_SERCOM_ALT);
  pinPeripheral(PIN_WIRE_SCL, PIO_SERCOM_ALT);

  SERCOM2->I2CM.CTRLA.bit.ENABLE = 1;
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_ENABLE)) return false;

  SERCOM2->I2CM.STATUS.bit.BUSSTATE = 1;  // Force IDLE
  return waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP) && SERCOM2->I2CM.STATUS.bit.BUSSTATE == 1;
}

// 9-clock SCL + STOP 开漏总线恢复（PA08=SDA, PA09=SCL）：
// 当 MCU 在从机输出低电平位期间复位或遭 EMI 打断时，从机会死拉 SDA=LOW 导致 ARBLOST。
bool recoverI2cBus() {
  SERCOM2->I2CM.CTRLA.bit.ENABLE = 0;
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_ENABLE)) return false;

  openDrainRelease(PIN_WIRE_SDA);
  openDrainRelease(PIN_WIRE_SCL);
  delayMicroseconds(5);

  for (uint8_t pulse = 0; pulse < 9; ++pulse) {
    openDrainLow(PIN_WIRE_SCL);
    delayMicroseconds(5);
    openDrainRelease(PIN_WIRE_SCL);
    const uint32_t stretchStart = micros();
    while (!readPinHigh(PIN_WIRE_SCL) &&
           static_cast<uint32_t>(micros() - stretchStart) < 50UL) {
    }
    delayMicroseconds(5);
  }

  // 发送标准开漏 STOP 条件：SCL 高电平期间 SDA 由低变高。
  openDrainLow(PIN_WIRE_SCL);
  delayMicroseconds(5);
  openDrainLow(PIN_WIRE_SDA);
  delayMicroseconds(5);
  openDrainRelease(PIN_WIRE_SCL);
  delayMicroseconds(5);
  openDrainRelease(PIN_WIRE_SDA);
  delayMicroseconds(5);

  return readPinHigh(PIN_WIRE_SCL) && readPinHigh(PIN_WIRE_SDA) && configureSercom2Master100k();
}

bool issueStop() {
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
    recoverI2cBus();
    return false;
  }
  SERCOM2->I2CM.CTRLB.reg = SERCOM_I2CM_CTRLB_CMD(3);
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
    recoverI2cBus();
    return false;
  }
  return true;
}

bool ensureBusReady() {
  const uint16_t status = SERCOM2->I2CM.STATUS.reg;
  const uint8_t busState = SERCOM2->I2CM.STATUS.bit.BUSSTATE;
  // 单主总线下发起事务前只应处于 IDLE(1) 或 OWNER(2)；若处于 UNKNOWN(0)/BUSY(3) 或残留故障位则恢复。
  if ((SERCOM2->I2CM.INTFLAG.reg & SERCOM_I2CM_INTFLAG_ERROR) != 0 ||
      (status & kI2cFaultStatusMask) != 0 || busState == 0 || busState == 3) {
    if (!recoverI2cBus()) return false;
  }
  return waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP);
}

bool startWriteAddress(uint8_t address) {
  if (!ensureBusReady()) return false;
  SERCOM2->I2CM.ADDR.reg = static_cast<uint32_t>(address << 1);
  const uint32_t startUs = micros();
  while (true) {
    const uint8_t flags = SERCOM2->I2CM.INTFLAG.reg;
    const uint16_t status = SERCOM2->I2CM.STATUS.reg;
    if ((flags & SERCOM_I2CM_INTFLAG_ERROR) != 0 || (status & kI2cFaultStatusMask) != 0) {
      recoverI2cBus();
      return false;
    }
    if ((flags & SERCOM_I2CM_INTFLAG_MB) != 0) {
      if ((status & SERCOM_I2CM_STATUS_RXNACK) != 0) {
        issueStop();
        return false;
      }
      return true;
    }
    if (static_cast<uint32_t>(micros() - startUs) >= kI2cByteTimeoutUs) {
      recoverI2cBus();
      return false;
    }
  }
}

bool sendMasterByte(uint8_t data) {
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
    recoverI2cBus();
    return false;
  }
  SERCOM2->I2CM.DATA.reg = data;
  const uint32_t startUs = micros();
  while (true) {
    const uint8_t flags = SERCOM2->I2CM.INTFLAG.reg;
    const uint16_t status = SERCOM2->I2CM.STATUS.reg;
    if ((flags & SERCOM_I2CM_INTFLAG_ERROR) != 0 || (status & kI2cFaultStatusMask) != 0) {
      recoverI2cBus();
      return false;
    }
    if ((flags & SERCOM_I2CM_INTFLAG_MB) != 0) {
      if ((status & SERCOM_I2CM_STATUS_RXNACK) != 0) {
        issueStop();
        return false;
      }
      return true;
    }
    if (static_cast<uint32_t>(micros() - startUs) >= kI2cByteTimeoutUs) {
      recoverI2cBus();
      return false;
    }
  }
}

bool initLowLevelBus() {
  // 调用一次 Wire.begin() 以打开 PM->APBCMASK 与 SERCOM2 GCLK0 核心时钟，随后接管恢复与 CTRLA 配置。
  Wire.begin();
  return initSercomSlowClock() && recoverI2cBus();
}

bool writeRegisterRaw(uint8_t address, uint8_t reg, uint8_t value) {
  if (!startWriteAddress(address)) return false;
  if (!sendMasterByte(reg)) return false;
  if (!sendMasterByte(value)) return false;
  return issueStop();
}

bool readRegistersRaw(uint8_t address, uint8_t reg, uint8_t* buffer, uint8_t count) {
  if (buffer == nullptr || count == 0) return false;
  if (!startWriteAddress(address)) return false;
  if (!sendMasterByte(reg)) return false;
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
    recoverI2cBus();
    return false;
  }

  // Repeated START + Read Address：硬件自动在地址 ACK 后时钟读入首字节并置位 SB。
  SERCOM2->I2CM.ADDR.reg = (static_cast<uint32_t>(address) << 1) | 1UL;
  uint32_t startUs = micros();
  while (true) {
    const uint8_t flags = SERCOM2->I2CM.INTFLAG.reg;
    const uint16_t status = SERCOM2->I2CM.STATUS.reg;
    if ((flags & SERCOM_I2CM_INTFLAG_ERROR) != 0 || (status & kI2cFaultStatusMask) != 0) {
      recoverI2cBus();
      return false;
    }
    if ((flags & SERCOM_I2CM_INTFLAG_SB) != 0) break;
    if ((flags & SERCOM_I2CM_INTFLAG_MB) != 0) {
      issueStop();
      return false;
    }
    if (static_cast<uint32_t>(micros() - startUs) >= (kI2cByteTimeoutUs * 2UL)) {
      recoverI2cBus();
      return false;
    }
  }

  buffer[0] = static_cast<uint8_t>(SERCOM2->I2CM.DATA.bit.DATA);

  for (uint8_t i = 1; i < count; ++i) {
    if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
      recoverI2cBus();
      return false;
    }
    // ACKACT=0 (ACK) + CMD=2 (继续读下一字节)
    SERCOM2->I2CM.CTRLB.reg = SERCOM_I2CM_CTRLB_CMD(2);
    if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
      recoverI2cBus();
      return false;
    }
    startUs = micros();
    while (true) {
      const uint8_t flags = SERCOM2->I2CM.INTFLAG.reg;
      const uint16_t status = SERCOM2->I2CM.STATUS.reg;
      if ((flags & SERCOM_I2CM_INTFLAG_ERROR) != 0 || (status & kI2cFaultStatusMask) != 0) {
        recoverI2cBus();
        return false;
      }
      if ((flags & SERCOM_I2CM_INTFLAG_SB) != 0) break;
      if ((flags & SERCOM_I2CM_INTFLAG_MB) != 0) {
        issueStop();
        return false;
      }
      if (static_cast<uint32_t>(micros() - startUs) >= kI2cByteTimeoutUs) {
        recoverI2cBus();
        return false;
      }
    }
    buffer[i] = static_cast<uint8_t>(SERCOM2->I2CM.DATA.bit.DATA);
  }

  // 末字节发送 NACK (ACKACT=1) + STOP (CMD=3)
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
    recoverI2cBus();
    return false;
  }
  SERCOM2->I2CM.CTRLB.reg = SERCOM_I2CM_CTRLB_ACKACT | SERCOM_I2CM_CTRLB_CMD(3);
  if (!waitSync(SERCOM_I2CM_SYNCBUSY_SYSOP)) {
    recoverI2cBus();
    return false;
  }
  return true;
}

#else  // Non-SAMD Arduino fallback (e.g., AVR)

bool initLowLevelBus() {
  Wire.begin();
  return true;
}

bool writeRegisterRaw(uint8_t address, uint8_t reg, uint8_t value) {
  Wire.beginTransmission(address);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool readRegistersRaw(uint8_t address, uint8_t reg, uint8_t* buffer, uint8_t count) {
  Wire.beginTransmission(address);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(address, count) != count) return false;
  for (uint8_t i = 0; i < count; ++i) buffer[i] = Wire.read();
  return true;
}

#endif

}  // namespace
#endif  // ARDUINO

Mpr121Hardware::Mpr121Hardware() : lastConfig_(config::defaults()) {
#ifndef ARDUINO
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    hostSim_[board].regs[0x5D] = mpr121_validation::DefaultConfig2AfterReset;
  }
#endif
}

bool Mpr121Hardware::busWriteRegister(uint8_t board, uint8_t reg, uint8_t value) {
  if (board >= touchmap::BoardCount) return false;
#ifdef ARDUINO
  return writeRegisterRaw(touchmap::BoardAddresses[board], reg, value);
#else
  HostBoardSim& sim = hostSim_[board];
  if (!sim.present) return false;
  if (sim.transientFailures > 0) {
    --sim.transientFailures;
    return false;
  }
  if (sim.registerFailures && sim.failWrites && sim.failureReg == reg) {
    --sim.registerFailures;
    return false;
  }
  if (reg == 0x80 && value == 0x63) {
    for (uint8_t r = 0x2B; r <= 0x7F; ++r) sim.regs[r] = 0;
    sim.regs[0x00] = 0;
    sim.regs[0x01] = 0;
    sim.regs[0x5C] = 0x10;
    sim.regs[0x5D] = mpr121_validation::DefaultConfig2AfterReset;
    sim.regs[0x5E] = 0x00;
    return true;
  }
  if (reg == 0x01) {
    sim.regs[0x01] = static_cast<uint8_t>(sim.regs[0x01] & ~(value & 0x80U));
    return true;
  }
  if (reg < sizeof(sim.regs)) sim.regs[reg] = value;
  return true;
#endif
}

bool Mpr121Hardware::busReadRegisters(uint8_t board, uint8_t reg, uint8_t* buffer,
                                      uint8_t count) const {
  if (board >= touchmap::BoardCount || buffer == nullptr || count == 0) return false;
#ifdef ARDUINO
  return readRegistersRaw(touchmap::BoardAddresses[board], reg, buffer, count);
#else
  const HostBoardSim& sim = hostSim_[board];
  if (!sim.present) return false;
  if (sim.transientFailures > 0) {
    --sim.transientFailures;
    return false;
  }
  if (sim.registerFailures && !sim.failWrites && sim.failureReg == reg) {
    --sim.registerFailures;
    return false;
  }
  if (static_cast<uint16_t>(reg) + count > sizeof(sim.regs)) return false;
  for (uint8_t i = 0; i < count; ++i) buffer[i] = sim.regs[reg + i];
  return true;
#endif
}

bool Mpr121Hardware::begin() {
#ifdef ARDUINO
  if (!initLowLevelBus()) return false;
#endif
  halted_ = false;
  healthCursor_ = 0;
  healthTimerInitialized_ = false;
  bool anyReady = false;
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    lastTouched_[board] = 0;
    consecutiveTouchFailures_[board] = 0;
    healthFailures_[board] = 0;
    const bool ok = configureHardware(board);
    online_[board] = ok;
    initialized_[board] = ok;
    if (ok) {
      anyReady = true;
    } else {
      recordI2cError(board);
    }
  }
  return anyReady;
}

bool Mpr121Hardware::configureHardware(uint8_t board) {
  if (board >= touchmap::BoardCount) return false;

  // 软复位（参考固件 MprSetup 同款：写 0x80=0x63，随后 delay(1)）。
  // 离线板首字节即 NACK 立即返回，不浪费 delay(1) 与后续事务，也不再经 Adafruit_MPR121 重复重置 Wire。
  if (!busWriteRegister(board, 0x80, 0x63)) return false;
#ifdef ARDUINO
  delay(1);
#endif
  // 进入 Stop Mode（ECR=0），此时才能写配置寄存器，并校验软复位后 CONFIG2(0x5D)==0x24。
  if (!busWriteRegister(board, 0x5E, 0x00)) return false;
  uint8_t config2 = 0;
  if (!busReadRegisters(board, 0x5D, &config2, 1) ||
      config2 != mpr121_validation::DefaultConfig2AfterReset) {
    return false;
  }

  bool ok = true;
  const auto write = [&](uint8_t reg, uint8_t registerValue) {
    if (!busWriteRegister(board, reg, registerValue)) ok = false;
  };

  // 基线跟踪 —— 上升沿（释放方向）：NCLR 必须是 0x0E(14)，不能是 1（防基线棘轮锁死）。
  write(0x2B, 1);     // MHDR
  write(0x2C, 1);     // NHDR
  write(0x2D, 0x0E);  // NCLR —— 必须是 14，不能是 1
  write(0x2E, 0);     // FDLR
  // 基线跟踪 —— 下降沿（触摸方向），同上取 1/5/1/0。
  write(0x2F, 1);  // MHDF
  write(0x30, 5);  // NHDF
  write(0x31, 1);  // NCLF
  write(0x32, 0);  // FDLF
  // 基线跟踪 —— 触摸期间（参考固件同样全 0，按住时不动 baseline）。
  write(0x33, 0);  // NHDT
  write(0x34, 0);  // NCLT
  write(0x35, 0);  // FDLT

  // 消抖：DR=1、DT=1，与参考固件 RELEASE_DEBOUNCE/TOUCH_DEBOUNCE 一致。
  write(0x5B, 0x11);

  // CONFIG1：FFI=0（6 个采样，丢掉最高最低后取平均）、CDC=0。
  write(0x5C, 0x00);

  // CONFIG2：CDT=1（0.5µs）、SFI=2（10 个采样）、ESI=0（1ms），合成 0x30。
  write(0x5D, static_cast<uint8_t>((mpr121_validation::ChargeDischargeTime << 5) |
                                   (mpr121_validation::DefaultSfi << 3) |
                                   mpr121_validation::DefaultEsi));

  // 自动配置（AN3889）：ARE/ACE 让 MPR121 自动搜索每电极的充放电电流/时间。
  write(0x7B, 0x0B);
  write(0x7C, 0x00);  // SCTS=0：保留每电极 CDT 搜索
  write(0x7D, 202);   // USL（3.3V）
  write(0x7F, 182);   // TL
  write(0x7E, 131);   // LSL

  // CL=10（baseline 追踪 + 首值装载）、ELE_EN=12，即参考固件的 0x8C。
  write(0x5E, mpr121_validation::RunningEcr);
  return ok;
}

bool Mpr121Hardware::applyBoardConfig(uint8_t board, const config::Config& value) {
  if (board >= touchmap::BoardCount) return false;
  bool boardSuccess = true;
  const auto writeChecked = [&](uint8_t reg, uint8_t registerValue) {
    const bool success = busWriteRegister(board, reg, registerValue);
    if (!success) recordI2cError(board);
    boardSuccess = success && boardSuccess;
  };
  writeChecked(0x5E, 0);
  for (uint8_t channel = 0; channel < 12; ++channel) {
    uint16_t delta = config::touchDelta(value, board, 0);
    const int8_t key = config::keyForChannel(value, board, channel);
    if (key >= 0) delta = config::touchDelta(value, board, value.electrodeOffsets[key]);
    uint8_t hardwareDelta = 0;
    uint8_t hardwareRelease = 0;
    if (!mpr121_validation::toHardwareThresholds(
            delta, mpr121_validation::SoftwareHysteresis, &hardwareDelta, &hardwareRelease)) {
      initialized_[board] = false;
      return false;
    }
    writeChecked(static_cast<uint8_t>(0x41 + channel * 2), hardwareDelta);
    writeChecked(static_cast<uint8_t>(0x42 + channel * 2), hardwareRelease);
  }
  const config::BoardConfig& boardConfig = value.boards[board];
  writeChecked(0x5B, static_cast<uint8_t>((boardConfig.releaseDebounce << 4) |
                                          boardConfig.touchDebounce));
  // CONFIG2 = CDT<<5 | SFI<<3 | ESI，必须保留 CDT=1（0.5µs）。
  writeChecked(0x5D, static_cast<uint8_t>((mpr121_validation::ChargeDischargeTime << 5) |
                                          (boardConfig.sfi << 3) | boardConfig.esi));
  writeChecked(0x5E, mpr121_validation::RunningEcr);
  initialized_[board] = boardSuccess;
  if (!boardSuccess) lastTouched_[board] = 0;
  return boardSuccess;
}
bool Mpr121Hardware::prepareBoard(uint8_t board) {
  if (online_[board] && initialized_[board]) {
    uint8_t autoconfig = 0;
    uint8_t baseline = 0;
    if (!busReadRegisters(board, 0x7B, &autoconfig, 1) ||
        !busReadRegisters(board, 0x2D, &baseline, 1)) {
      recordI2cError(board);
      initialized_[board] = false;
      lastTouched_[board] = 0;
      consecutiveTouchFailures_[board] = 0;
      return false;
    }
    if (autoconfig == 0x0B && baseline == 0x0E) return true;
  }
  lastTouched_[board] = 0;
  consecutiveTouchFailures_[board] = 0;
  const bool ok = configureHardware(board);
  online_[board] = ok;
  initialized_[board] = ok;
  if (!ok) recordI2cError(board);
  return ok;
}


bool Mpr121Hardware::reinitBoard(uint8_t board) {
  if (board >= touchmap::BoardCount) return false;
  lastTouched_[board] = 0;
  consecutiveTouchFailures_[board] = 0;
  if (!configureHardware(board)) {
    online_[board] = false;
    initialized_[board] = false;
    lastTouched_[board] = 0;
    return false;
  }
  online_[board] = true;
  if (!applyBoardConfig(board, lastConfig_)) {
    initialized_[board] = false;
    lastTouched_[board] = 0;
    return false;
  }
  initialized_[board] = true;
  consecutiveTouchFailures_[board] = 0;
  healthFailures_[board] = 0;
  return true;
}

void Mpr121Hardware::resetAll() {
  halted_ = false;
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    lastTouched_[board] = 0;
    consecutiveTouchFailures_[board] = 0;
    healthFailures_[board] = 0;
    // 无条件重探测所有 4 块板（包括此前离线的板卡），并重跑完整 configureHardware。
    const bool ok = configureHardware(board);
    online_[board] = ok;
    initialized_[board] = ok;
    if (!ok) recordI2cError(board);
  }
}

void Mpr121Hardware::haltAll() {
  halted_ = true;
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    lastTouched_[board] = 0;
    consecutiveTouchFailures_[board] = 0;
    if (!online_[board] || !busWriteRegister(board, 0x5E, 0)) {
      recordI2cError(board);
    }
  }
}

bool Mpr121Hardware::applyValidated(const config::Config& value, bool requireAll) {
  if (!config::validate(value)) return false;
  // 先校验所有通道阈值均可表示，避免写到一半才发现配置越界。
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    for (uint8_t channel = 0; channel < 12; ++channel) {
      uint16_t delta = config::touchDelta(value, board, 0);
      const int8_t key = config::keyForChannel(value, board, channel);
      if (key >= 0) delta = config::touchDelta(value, board, value.electrodeOffsets[key]);
      uint8_t hwTouch = 0;
      uint8_t hwRelease = 0;
      if (!mpr121_validation::toHardwareThresholds(
              delta, mpr121_validation::SoftwareHysteresis, &hwTouch, &hwRelease)) {
        return false;
      }
    }
  }

  const bool wasHalted = halted_;
  halted_ = false;
  bool allOk = true;
  bool anyOk = false;
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    const bool ok = prepareBoard(board) && applyBoardConfig(board, value);
    allOk = allOk && ok;
    anyOk = anyOk || ok;
  }
  if (requireAll && !allOk) {
    for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
      if (prepareBoard(board)) applyBoardConfig(board, lastConfig_);
    }
    if (wasHalted) haltAll();
    return false;
  }
  if (anyOk) lastConfig_ = value;
  return requireAll ? allOk : anyOk;
}

bool Mpr121Hardware::applyConfig(const config::Config& value) {
  return applyValidated(value, true);
}

bool Mpr121Hardware::startAll(const config::Config& value) {
  return applyValidated(value, false);
}

uint16_t Mpr121Hardware::filtered(uint8_t board, uint8_t channel) const {
  if (board >= touchmap::BoardCount || channel >= 12 || !online_[board] || !initialized_[board]) return 0;
  uint8_t raw[2] = {};
  if (!busReadRegisters(board, static_cast<uint8_t>(0x04 + channel * 2), raw, 2)) return 0;
  const uint16_t value =
      static_cast<uint16_t>(raw[0]) | (static_cast<uint16_t>(raw[1]) << 8);
  return value <= 1023 ? value : 0;
}

uint16_t Mpr121Hardware::baseline(uint8_t board, uint8_t channel) const {
  if (board >= touchmap::BoardCount || channel >= 12 || !online_[board] || !initialized_[board]) return 0;
  uint8_t base = 0;
  if (!busReadRegisters(board, static_cast<uint8_t>(0x1E + channel), &base, 1)) return 0;
  uint16_t value = static_cast<uint16_t>(base) << 2;
#ifndef ARDUINO
  value = static_cast<uint16_t>(value | hostBaselineRemainder_[board * 12 + channel]);
#endif
  return value;
}

bool Mpr121Hardware::readSignal(uint8_t board, uint8_t channel, uint16_t* f, uint16_t* b) {
  if (board >= touchmap::BoardCount || channel >= 12 || !f || !b || !online_[board] || !initialized_[board]) return false;
  uint8_t raw[2] = {};
  uint8_t base = 0;
  if (!busReadRegisters(board, static_cast<uint8_t>(0x04 + channel * 2), raw, 2) ||
      !busReadRegisters(board, static_cast<uint8_t>(0x1E + channel), &base, 1)) {
    recordI2cError(board);
    return false;
  }
  *f = static_cast<uint16_t>(raw[0]) | (static_cast<uint16_t>(raw[1]) << 8);
  *b = static_cast<uint16_t>(base) << 2;
#ifndef ARDUINO
  *b = static_cast<uint16_t>(*b | hostBaselineRemainder_[board * 12 + channel]);
#endif
  if (*f > 1023) {
    recordI2cError(board);
    *f = 0;
    return false;
  }
  return *f > 0 && *b > 0 && *b <= 1023;
}

bool Mpr121Hardware::readAndHealTouchStatus(uint8_t board, uint16_t* cleanBits) {
  if (board >= touchmap::BoardCount || cleanBits == nullptr || !online_[board] || !initialized_[board]) return false;
  uint8_t raw[2] = {};
  if (!busReadRegisters(board, 0x00, raw, 2)) {
    recordI2cError(board);
    return false;
  }
  const uint16_t raw16 =
      static_cast<uint16_t>(raw[0]) | (static_cast<uint16_t>(raw[1]) << 8);
  if ((raw16 & mpr121_validation::TouchOverCurrentFlag) != 0) {
    // OVCF 置位时芯片已锁死在 Stop Mode：写 0x01=0x80 清标志、记错误并单板重初始化自愈。
    busWriteRegister(board, 0x01, 0x80);
    recordI2cError(board);
    reinitBoard(board);
    return false;
  }
  *cleanBits = static_cast<uint16_t>(raw16 & mpr121_validation::TouchChannelMask);
  return true;
}

bool Mpr121Hardware::readTouchStatus(uint8_t board, uint16_t* value) {
  if (board >= touchmap::BoardCount || !value || !online_[board] || !initialized_[board]) return false;
  uint16_t clean = 0;
  if (!readAndHealTouchStatus(board, &clean)) return false;
  consecutiveTouchFailures_[board] = 0;
  lastTouched_[board] = clean;
  *value = clean;
  return true;
}

uint16_t Mpr121Hardware::touched(uint8_t board) {
  if (board >= touchmap::BoardCount || !online_[board] || !initialized_[board]) return 0;
  uint16_t clean = 0;
  if (readAndHealTouchStatus(board, &clean)) {
    consecutiveTouchFailures_[board] = 0;
    lastTouched_[board] = clean;
    return clean;
  }
  if (consecutiveTouchFailures_[board] < 255) ++consecutiveTouchFailures_[board];
  if (consecutiveTouchFailures_[board] <= mpr121_validation::MaxTouchDeglitchFailures) {
    return lastTouched_[board];
  }
  lastTouched_[board] = 0;
  return 0;
}

void Mpr121Hardware::pollHealth(uint32_t nowMs, const bool* boardEnabled) {
  if (halted_) return;
  if (healthTimerInitialized_ &&
      static_cast<uint32_t>(nowMs - lastHealthPollMs_) < mpr121_validation::HealthPollIntervalMs) {
    return;
  }
  healthTimerInitialized_ = true;
  lastHealthPollMs_ = nowMs;

  const uint8_t board = healthCursor_;
  healthCursor_ = static_cast<uint8_t>((healthCursor_ + 1) % touchmap::BoardCount);
  if (boardEnabled != nullptr && !boardEnabled[board]) return;

  if (!online_[board] || !initialized_[board]) {
    reinitBoard(board);
    return;
  }

  uint8_t ecr = 0;
  if (!busReadRegisters(board, 0x5E, &ecr, 1)) {
    recordI2cError(board);
    if (healthFailures_[board] < 255) ++healthFailures_[board];
    if (healthFailures_[board] >= 2) {
      online_[board] = false;
      initialized_[board] = false;
      lastTouched_[board] = 0;
      consecutiveTouchFailures_[board] = 0;
    }
    return;
  }

  healthFailures_[board] = 0;
  if (ecr != mpr121_validation::RunningEcr) {
    // ESD 或瞬时掉电导致单块 MPR121 POR 复位回 ECR=0x00：记录并自动单板恢复。
    recordI2cError(board);
    reinitBoard(board);
  }
}

void Mpr121Hardware::snapshot(uint16_t filteredValues[touchmap::ChannelCount],
                              uint16_t baselineValues[touchmap::ChannelCount],
                              uint8_t status[touchmap::BoardCount]) {
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    status[board] = static_cast<uint8_t>((online_[board] ? 1 : 0) |
                                         (initialized_[board] ? 2 : 0));
    if (!online_[board] || !initialized_[board]) {
      for (uint8_t channel = 0; channel < 12; ++channel) {
        const uint8_t index = static_cast<uint8_t>(board * 12 + channel);
        filteredValues[index] = 0;
        baselineValues[index] = 0;
      }
      if (i2cErrorSinceSnapshot_[board]) status[board] |= 8;
      i2cErrorSinceSnapshot_[board] = false;
      continue;
    }

    uint8_t filteredRaw[24] = {};
    uint8_t baselineRaw[12] = {};
    if (!busReadRegisters(board, 0x04, filteredRaw, 24)) {
      recordI2cError(board);
      for (uint8_t channel = 0; channel < 12; ++channel) {
        const uint8_t index = static_cast<uint8_t>(board * 12 + channel);
        filteredValues[index] = 0;
        baselineValues[index] = 0;
      }
      if (i2cErrorSinceSnapshot_[board]) status[board] |= 8;
      i2cErrorSinceSnapshot_[board] = false;
      continue;
    }

    const bool baselineOk = busReadRegisters(board, 0x1E, baselineRaw, 12);
    if (!baselineOk) recordI2cError(board);
    bool corruptFiltered = false;
    for (uint8_t channel = 0; channel < 12; ++channel) {
      const uint8_t index = static_cast<uint8_t>(board * 12 + channel);
      const uint16_t rawFiltered =
          static_cast<uint16_t>(filteredRaw[channel * 2]) |
          (static_cast<uint16_t>(filteredRaw[channel * 2 + 1]) << 8);
      if (rawFiltered > 1023) {
        filteredValues[index] = 0;
        corruptFiltered = true;
      } else {
        filteredValues[index] = rawFiltered;
      }
      uint16_t decodedBaseline =
          baselineOk ? static_cast<uint16_t>(baselineRaw[channel]) << 2 : 0;
#ifndef ARDUINO
      if (baselineOk) {
        decodedBaseline = static_cast<uint16_t>(decodedBaseline | hostBaselineRemainder_[index]);
      }
#endif
      baselineValues[index] = decodedBaseline;
      if (baselineValues[index] != 0) status[board] |= 4;
    }
    if (corruptFiltered) recordI2cError(board);
    // 必须在本次快照全部寄存器读取与校验完成后再置 bit3 并清锁存，避免当帧 I2C 错误被吞。
    if (i2cErrorSinceSnapshot_[board]) status[board] |= 8;
    i2cErrorSinceSnapshot_[board] = false;
  }
}

void Mpr121Hardware::snapshotPartial(uint16_t filteredValues[touchmap::ChannelCount],
                                     uint16_t baselineValues[touchmap::ChannelCount],
                                     uint8_t status[touchmap::BoardCount],
                                     bool wantFiltered, bool wantBaseline,
                                     const bool* boardEnabled) {
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    status[board] = static_cast<uint8_t>((online_[board] ? 1 : 0) |
                                         (initialized_[board] ? 2 : 0));
    const bool boardActive =
        boardEnabled != nullptr && board < touchmap::BoardCount && boardEnabled[board];
    if (!online_[board] || !initialized_[board] || !boardActive || (!wantFiltered && !wantBaseline)) {
      for (uint8_t channel = 0; channel < 12; ++channel) {
        const uint8_t index = static_cast<uint8_t>(board * 12 + channel);
        filteredValues[index] = 0;
        baselineValues[index] = 0;
      }
      if (i2cErrorSinceSnapshot_[board]) status[board] |= 8;
      i2cErrorSinceSnapshot_[board] = false;
      continue;
    }

    uint8_t filteredRaw[24] = {};
    uint8_t baselineRaw[12] = {};
    bool filteredOk = true;
    bool baselineOk = true;
    if (wantFiltered) {
      filteredOk = busReadRegisters(board, 0x04, filteredRaw, 24);
      if (!filteredOk) recordI2cError(board);
    }
    if (wantBaseline) {
      baselineOk = busReadRegisters(board, 0x1E, baselineRaw, 12);
      if (!baselineOk) recordI2cError(board);
    }
    if (wantFiltered && wantBaseline && (!filteredOk || !baselineOk)) {
      filteredOk = false;
      baselineOk = false;
    }
    bool corruptFiltered = false;
    for (uint8_t channel = 0; channel < 12; ++channel) {
      const uint8_t index = static_cast<uint8_t>(board * 12 + channel);
      if (wantFiltered && filteredOk) {
        const uint16_t rawFiltered =
            static_cast<uint16_t>(filteredRaw[channel * 2]) |
            (static_cast<uint16_t>(filteredRaw[channel * 2 + 1]) << 8);
        if (rawFiltered > 1023) {
          filteredValues[index] = 0;
          corruptFiltered = true;
        } else {
          filteredValues[index] = rawFiltered;
        }
      } else {
        filteredValues[index] = 0;
      }

      if (wantBaseline && baselineOk && !(wantFiltered && filteredOk &&
          (static_cast<uint16_t>(filteredRaw[channel * 2]) |
           (static_cast<uint16_t>(filteredRaw[channel * 2 + 1]) << 8)) > 1023)) {
        uint16_t decodedBaseline = static_cast<uint16_t>(baselineRaw[channel]) << 2;
#ifndef ARDUINO
        decodedBaseline = static_cast<uint16_t>(decodedBaseline | hostBaselineRemainder_[index]);
#endif
        baselineValues[index] = decodedBaseline;
      } else {
        baselineValues[index] = 0;
      }
      if (baselineValues[index] != 0) status[board] |= 4;
    }
    if (corruptFiltered) recordI2cError(board);
    if (i2cErrorSinceSnapshot_[board]) status[board] |= 8;
    i2cErrorSinceSnapshot_[board] = false;
  }
}
void Mpr121Hardware::clearI2cErrorSnapshot() {
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) i2cErrorSinceSnapshot_[board] = false;
}


void Mpr121Hardware::recordI2cError(uint8_t board) {
  if (board >= touchmap::BoardCount) return;
  i2cErrorSinceSnapshot_[board] = true;
  if (i2cErrors_ != 0xFFFF) ++i2cErrors_;
}

bool Mpr121Hardware::boardOnline(uint8_t board) const {
  return board < touchmap::BoardCount && online_[board];
}

bool Mpr121Hardware::boardInitialized(uint8_t board) const {
  return board < touchmap::BoardCount && initialized_[board];
}

bool Mpr121Hardware::anyInitialized() const {
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    if (online_[board] && initialized_[board]) return true;
  }
  return false;
}

bool Mpr121Hardware::allInitialized() const {
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    if (!online_[board] || !initialized_[board]) return false;
  }
  return true;
}

bool Mpr121Hardware::allOnline() const {
  for (uint8_t board = 0; board < touchmap::BoardCount; ++board) {
    if (!online_[board]) return false;
  }
  return true;
}

void Mpr121Hardware::setHostSample(uint8_t board, uint8_t channel,
                                   uint16_t filteredValue, uint16_t baselineValue) {
#ifndef ARDUINO
  if (board < touchmap::BoardCount && channel < 12) {
    const uint8_t index = static_cast<uint8_t>(board * 12 + channel);
    hostSim_[board].regs[0x04 + channel * 2] = static_cast<uint8_t>(filteredValue & 0xFF);
    hostSim_[board].regs[0x04 + channel * 2 + 1] = static_cast<uint8_t>((filteredValue >> 8) & 0xFF);
    hostSim_[board].regs[0x1E + channel] = static_cast<uint8_t>(baselineValue >> 2);
    hostBaselineRemainder_[index] = static_cast<uint8_t>(baselineValue & 0x03U);
  }
#else
  (void)board;
  (void)channel;
  (void)filteredValue;
  (void)baselineValue;
#endif
}

#ifndef ARDUINO
void Mpr121Hardware::setHostBoardPresent(uint8_t board, bool present) {
  if (board < touchmap::BoardCount) hostSim_[board].present = present;
}

void Mpr121Hardware::injectHostI2cFailures(uint8_t board, uint8_t count) {
  if (board < touchmap::BoardCount) hostSim_[board].transientFailures = count;
}
void Mpr121Hardware::failHostRegisterAccess(uint8_t board, uint8_t reg, bool write, uint8_t count) {
  if (board >= touchmap::BoardCount) return;
  hostSim_[board].failureReg = reg;
  hostSim_[board].failWrites = write;
  hostSim_[board].registerFailures = count;
}


void Mpr121Hardware::setHostTouchStatusRaw(uint8_t board, uint16_t raw16) {
  if (board < touchmap::BoardCount) {
    hostSim_[board].regs[0x00] = static_cast<uint8_t>(raw16 & 0xFF);
    hostSim_[board].regs[0x01] = static_cast<uint8_t>((raw16 >> 8) & 0xFF);
  }
}

void Mpr121Hardware::setHostRegister(uint8_t board, uint8_t reg, uint8_t value) {
  if (board < touchmap::BoardCount && reg < sizeof(hostSim_[board].regs)) {
    hostSim_[board].regs[reg] = value;
    if (reg >= 0x1E && reg < 0x1E + 12) {
      hostBaselineRemainder_[board * 12 + (reg - 0x1E)] = 0;
    }
  }
}

uint8_t Mpr121Hardware::hostRegister(uint8_t board, uint8_t reg) const {
  if (board < touchmap::BoardCount && reg < sizeof(hostSim_[board].regs)) {
    return hostSim_[board].regs[reg];
  }
  return 0;
}
#endif
