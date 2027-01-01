#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <vector>

// Match the main host suite: checks and their side effects must run in Release.
#undef assert
#define assert(condition) do { if (!(condition)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); std::exit(1); } } while (0)

#include "../src/main.cpp"

struct Input {
  std::vector<uint8_t> bytes;
  std::size_t offset = 0;
  uint32_t clock = 0;
  uint32_t tick = 0;
  void run() {
    currentTime = clock;
    serviceInput([&]() { return offset < bytes.size(); },
                 [&]() { return bytes[offset++]; },
                 [&]() { const uint32_t result = clock; clock += tick; return result; });
  }
  void drain() {
    for (unsigned i = 0; i < 1000 && (offset < bytes.size() || framedParser.hasPending()); ++i) run();
    // One final iteration drains rejected bytes after the last input byte.
    run();
    assert(offset == bytes.size() && !framedParser.hasPending());
  }
};

static std::vector<uint8_t> frame(uint8_t type, uint16_t sequence,
                                  const std::vector<uint8_t>& payload = {}) {
  uint8_t bytes[protocol::MaxFrameLength];
  uint16_t length = 0;
  assert(protocol::encodeFrame(type, sequence, payload.empty() ? nullptr : payload.data(),
                               static_cast<uint16_t>(payload.size()), bytes, sizeof(bytes), &length));
  return std::vector<uint8_t>(bytes, bytes + length);
}

static void append(std::vector<uint8_t>& to, const std::vector<uint8_t>& from) {
  to.insert(to.end(), from.begin(), from.end());
}

int main() {
  const std::vector<uint8_t> legacy = {'{', 'x', 'x', protocol::LegacyHalt, 'x', '}'};
  Input input;
  input.bytes = frame(protocol::TypeVersion, 1, legacy);
  input.bytes.back() ^= 1;
  input.drain();
  assert(!mpr.isHalted());

  input = Input{};
  input.bytes = frame(protocol::TypeVersion, 2, legacy);
  input.bytes.resize(input.bytes.size() - 2);
  input.drain();
  input.clock += protocol::FrameTimeoutMs;
  input.drain();
  assert(!mpr.isHalted());

  auto enter = frame(protocol::TypeEnterConfig, 3);
  input = Input{};
  input.bytes = frame(protocol::TypeVersion, 4, enter);
  input.bytes.back() ^= 1;
  input.drain();
  assert(mode == FirmwareMode::CONFIG_IDLE);

  input = Input{};
  input.bytes = frame(protocol::TypeExitConfig, 5);
  append(input.bytes, legacy);
  input.drain();
  assert(mode == FirmwareMode::GAME && mpr.isHalted());

  input = Input{};
  input.bytes = enter;
  append(input.bytes, legacy);
  input.drain();
  assert(mode == FirmwareMode::CONFIG_IDLE && !mpr.isHalted());

  auto partial = frame(protocol::TypeVersion, 6);
  input = Input{};
  input.bytes.assign(partial.begin(), partial.begin() + 4);
  input.drain();
  mode = FirmwareMode::GAME;
  clearSession();
  input = Input{};
  input.bytes.assign(partial.begin() + 4, partial.end());
  input.drain();
  assert(mode == FirmwareMode::GAME && !framedParser.active());

  // Many complete requests must span batches, while every batch makes progress.
  input = Input{};
  for (uint16_t i = 0; i < 100; ++i) append(input.bytes, frame(protocol::TypeVersion, i));
  input.run();
  assert(input.offset > 0 && input.offset <= 64 && input.offset < input.bytes.size());
  input.drain();

  // A time-consuming operation cannot consume the rest of the input in one call.
  input = Input{};
  input.bytes = frame(protocol::TypeVersion, 7);
  append(input.bytes, frame(protocol::TypeVersion, 8));
  input.tick = 4;
  input.run();
  assert(input.offset > 0 && input.offset < input.bytes.size());
  input.tick = 0;
  input.drain();

  // Replay of nested corrupt candidates is bounded and does not discard the tail.
  auto inner = frame(protocol::TypeVersion, 10, enter);
  inner.back() ^= 1;
  auto nested = frame(protocol::TypeVersion, 9, inner);
  nested.back() ^= 1;
  input = Input{};
  input.bytes = nested;
  append(input.bytes, frame(protocol::TypeExitConfig, 11));
  input.run();
  assert(input.offset <= 64);
  input.drain();
  assert(mode == FirmwareMode::GAME);
  return 0;
}
