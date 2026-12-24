#include "cx/journal.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <system_error>

#include "cx/crc32c.hpp"

namespace cx {
namespace {

struct Record {
  std::uint64_t index = 0;  // position in the journal, so a stale or moved record is caught
  Command command;
  std::uint32_t unused = 0;
  std::uint32_t crc = 0;  // of everything above
};
static_assert(sizeof(Record) == 64);

struct Header {
  std::array<char, 8> magic = {'C', 'X', 'J', 'R', 'N', 'L', '0', '1'};
  std::uint32_t instruments = 0;
  std::uint32_t participants = 0;
  std::uint32_t max_open_orders = 0;
  Qty max_order_qty = 0;
  Price market_collar = 0;
  std::uint32_t unused_a = 0;
  std::uint64_t created_ns = 0;  // identifies this journal; not part of the configuration
  std::array<std::uint32_t, 5> unused_b{};
  std::uint32_t crc = 0;
};
static_assert(sizeof(Header) == 64);

template <class T>
std::uint32_t checksum(const T& t) {
  return crc32c(&t, offsetof(T, crc));
}

Header header_for(const EngineConfig& c, std::uint64_t created_ns) {
  Header h;
  h.created_ns = created_ns;
  h.instruments = c.instruments;
  h.participants = c.participants;
  h.max_open_orders = c.max_open_orders;
  h.max_order_qty = c.max_order_qty;
  h.market_collar = c.market_collar;
  h.crc = checksum(h);
  return h;
}

[[noreturn]] void fail(const char* what) {
  throw std::system_error(errno, std::generic_category(), what);
}

void write_all(int fd, const void* data, std::size_t n) {
  const char* p = static_cast<const char*>(data);
  while (n > 0) {
    const ssize_t k = ::write(fd, p, n);
    if (k < 0) {
      if (errno == EINTR) continue;
      fail("journal write");
    }
    p += k;
    n -= static_cast<std::size_t>(k);
  }
}

std::size_t read_up_to(int fd, void* data, std::size_t n) {
  char* p = static_cast<char*>(data);
  std::size_t got = 0;
  while (got < n) {
    const ssize_t k = ::read(fd, p + got, n - got);
    if (k < 0) {
      if (errno == EINTR) continue;
      fail("journal read");
    }
    if (k == 0) break;
    got += static_cast<std::size_t>(k);
  }
  return got;
}

}  // namespace

Journal::Journal(const std::string& path, const EngineConfig& config, Durability durability,
                 const std::function<void(const Command&)>& replay)
    : durability_(durability) {
  fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd_ < 0) fail("journal open");
  try {
    Header found;
    const std::size_t header_bytes = read_up_to(fd_, &found, sizeof found);
    if (header_bytes < sizeof found) {  // new file, or a crash while creating it
      if (::ftruncate(fd_, 0) != 0 || ::lseek(fd_, 0, SEEK_SET) < 0) fail("journal reset");
      const auto now = std::chrono::system_clock::now().time_since_epoch();
      id_ = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
      const Header fresh = header_for(config, id_);
      write_all(fd_, &fresh, sizeof fresh);
      if (durability_ == Durability::Disk && ::fdatasync(fd_) != 0) fail("journal sync");
      return;
    }
    const Header expected = header_for(config, found.created_ns);
    if (std::memcmp(&found, &expected, sizeof found) != 0) {
      throw std::runtime_error("journal was written by an engine with a different configuration");
    }

    id_ = found.created_ns;

    std::vector<Record> chunk(4096);
    bool damaged = false;
    while (true) {
      const std::size_t bytes = read_up_to(fd_, chunk.data(), chunk.size() * sizeof(Record));
      const std::size_t whole = bytes / sizeof(Record);
      for (std::size_t i = 0; i < whole; ++i) {
        const Record& r = chunk[i];
        const bool intact = r.crc == checksum(r);
        if (damaged) {
          // A good record after a bad one means lost history, not an unfinished write.
          if (intact) throw std::runtime_error("journal is corrupt in the middle");
        } else if (intact && r.index == next_index_) {
          replay(r.command);
          ++next_index_;
        } else {
          damaged = true;
        }
      }
      if (bytes < chunk.size() * sizeof(Record)) break;
    }
    const auto end = static_cast<off_t>(sizeof(Header) + next_index_ * sizeof(Record));
    if (::ftruncate(fd_, end) != 0 || ::lseek(fd_, end, SEEK_SET) < 0) fail("journal truncate");
  } catch (...) {
    ::close(fd_);
    throw;
  }
}

Journal::~Journal() { ::close(fd_); }

void Journal::append(const Command& c) {
  Record r;
  r.index = next_index_++;
  r.command = c;
  r.crc = checksum(r);
  const std::size_t at = buffer_.size();
  buffer_.resize(at + sizeof r);
  std::memcpy(buffer_.data() + at, &r, sizeof r);
}

void Journal::commit() {
  if (buffer_.empty()) return;
  write_all(fd_, buffer_.data(), buffer_.size());
  if (durability_ == Durability::Disk && ::fdatasync(fd_) != 0) fail("journal sync");
  buffer_.clear();
}

}  // namespace cx
