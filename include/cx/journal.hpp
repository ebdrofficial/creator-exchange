// Write-ahead log of commands.
//
// The engine is deterministic, so the ordered list of commands *is* the exchange's
// state. Commands are written here before they are applied, and results are released
// only after the write, so anything a client has been told about survives a crash.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "cx/engine.hpp"
#include "cx/types.hpp"

namespace cx {

enum class Durability {
  Process,  // write(): survives the process crashing
  Disk,     // write() + fdatasync(): survives the machine losing power
};

class Journal {
 public:
  // Opens or creates a journal and hands every stored command to `replay`, in order.
  // A half-written record at the end (a crash mid-write) is cut off. Damage anywhere
  // else, or a journal from a differently configured engine, throws.
  Journal(const std::string& path, const EngineConfig& config, Durability durability,
          const std::function<void(const Command&)>& replay);
  ~Journal();
  Journal(const Journal&) = delete;
  Journal& operator=(const Journal&) = delete;

  // Buffers a command. Nothing is safe until commit() returns.
  void append(const Command& c);
  // One write (and at most one fdatasync) for the whole batch.
  void commit();

  std::uint64_t size() const { return next_index_; }
  // Fixed when the file is created, so it stays the same across restarts.
  std::uint64_t id() const { return id_; }

 private:
  int fd_ = -1;
  Durability durability_;
  std::uint64_t next_index_ = 0;
  std::uint64_t id_ = 0;
  std::vector<std::byte> buffer_;
};

}  // namespace cx
