// "--name value" and "--flag" command-line options.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace cx {

class Args {
 public:
  Args(int argc, char** argv, const char* usage) : args_(argv + 1, argv + argc) {
    if (flag("--help")) {
      std::puts(usage);
      std::exit(0);
    }
  }
  bool flag(const std::string& name) const { return find(name) != args_.size(); }
  std::string text(const std::string& name, const std::string& fallback) const {
    const std::size_t i = find(name);
    return i + 1 < args_.size() ? args_[i + 1] : fallback;
  }
  std::uint64_t number(const std::string& name, std::uint64_t fallback) const {
    const std::string t = text(name, "");
    return t.empty() ? fallback : std::stoull(t);
  }

 private:
  std::size_t find(const std::string& name) const {
    std::size_t i = 0;
    while (i < args_.size() && args_[i] != name) ++i;
    return i;
  }
  std::vector<std::string> args_;
};

}  // namespace cx
