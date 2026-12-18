/// Regression test for RTMPStream::Chunk::Parse: 32-bit extended timestamps are unsigned. An encoder
/// that has been running for more than 2^31 ms (24.9 days) opens a new connection with an absolute
/// timestamp that has the top bit set. That must come out as the same positive time, not as a
/// negative one. Out-of-spec negative deltas, which some clients send, must keep working.
#include <mist/rtmpchunks.h>
#include <mist/socket.h>

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

static const uint8_t CS_ID = 6;

static std::string be(uint32_t val, int bytes){
  std::string r;
  while (bytes--){r += (char)((val >> (bytes * 8)) & 0xFF);}
  return r;
}

/// One complete message. Type 0x00 carries an absolute timestamp, type 0x40 a delta. Payloads over
/// the chunk size continue in type 0xC0 chunks, which repeat the extended timestamp.
static std::string message(uint8_t type, uint32_t ts, size_t len = 16){
  bool extended = ts >= 0xFFFFFF;
  std::string r(1, (char)(type | CS_ID));
  r += be(extended ? 0xFFFFFF : ts, 3);
  r += be(len, 3);
  r += (char)9; // video
  if (type == 0x00){r += std::string("\001\000\000\000", 4);}
  if (extended){r += be(ts, 4);}
  for (size_t sent = 0; sent < len;){
    if (sent){
      r += (char)(0xC0 | CS_ID);
      if (extended){r += be(ts, 4);}
    }
    size_t part = len - sent;
    if (part > RTMPStream::chunk_rec_max){part = RTMPStream::chunk_rec_max;}
    r.append(part, 'x');
    sent += part;
  }
  return r;
}

static size_t testCount = 0;
static size_t failures = 0;

/// Parses the messages as one new connection and compares the resulting timestamps.
static void check(const std::string &title, const std::vector<std::string> &messages, const std::vector<uint64_t> &want){
  RTMPStream::lastrecv.clear();
  Socket::Buffer buf;
  buf.splitter.clear();
  for (size_t i = 0; i < messages.size(); ++i){buf.append(messages[i]);}
  RTMPStream::Chunk next;
  std::vector<uint64_t> got;
  while (next.Parse(buf)){got.push_back(next.timestamp);}
  bool ok = (got == want);
  if (!ok){++failures;}
  std::cout << (ok ? "ok " : "not ok ") << ++testCount << " - " << title << std::endl;
  if (!ok){
    std::cout << "# got:";
    for (size_t i = 0; i < got.size(); ++i){std::cout << " " << (int64_t)got[i];}
    std::cout << std::endl << "# want:";
    for (size_t i = 0; i < want.size(); ++i){std::cout << " " << (int64_t)want[i];}
    std::cout << std::endl;
  }
}

int main(){
  const uint64_t half = 0x80000000ull;
  std::cout << "TAP version 14" << std::endl << "1..10" << std::endl;

  check("extended timestamp below 2^31 ms", {message(0x00, half - 1000), message(0x40, 33)}, {half - 1000, half - 967});
  check("new connection above 2^31 ms, then deltas", {message(0x00, half + 12600000), message(0x40, 33), message(0x40, 33)},
        {half + 12600000, half + 12600033, half + 12600066});
  check("deltas crossing 2^31 ms", {message(0x00, half - 20), message(0x40, 33), message(0x40, 33)},
        {half - 20, half + 13, half + 46});
  check("absolute timestamps crossing 2^31 ms", {message(0x00, half - 20), message(0x00, half + 13), message(0x00, half + 46)},
        {half - 20, half + 13, half + 46});
  check("message of several chunks above 2^31 ms", {message(0x00, half + 5000, 300), message(0x40, 33, 300)},
        {half + 5000, half + 5033});
  check("new connection just before the 2^32 ms wrap", {message(0x00, 0xFFFFFF00u), message(0x40, 33)},
        {0xFFFFFF00ull, 0xFFFFFF21ull});
  check("negative delta", {message(0x00, 1000), message(0x40, (uint32_t)-20), message(0x40, 33)}, {1000, 980, 1013});
  // NMW-3550: an extended timestamp in a type 0x40 header is a delta, and a message has one time
  const uint64_t big = 0x1000000ull; // 4.66 hours: the smallest delta that needs the extended field
  check("extended delta is added to the previous time", {message(0x00, 1000), message(0x40, big), message(0x40, 33)},
        {1000, 1000 + big, 1000 + big + 33});
  check("extended delta on a message of several chunks", {message(0x00, 1000), message(0x40, big, 300), message(0x40, 33)},
        {1000, 1000 + big, 1000 + big + 33});
  check("negative delta on a message of several chunks", {message(0x00, 1000), message(0x40, (uint32_t)-20, 300), message(0x40, 33)},
        {1000, 980, 1013});
  return failures ? 1 : 0;
}
