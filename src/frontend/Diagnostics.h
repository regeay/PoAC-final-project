// Error reporting.

#pragma once

#include <iosfwd>
#include <string>

namespace sysy {

class Diagnostics {
public:
  explicit Diagnostics(std::ostream &out, std::string filename)
      : out_(out), filename_(std::move(filename)) {}

  void error(int line, int column, const std::string &message);
  bool hasErrors() const { return errors_ > 0; }
  int errorCount() const { return errors_; }

private:
  std::ostream &out_;
  std::string filename_;
  int errors_ = 0;
};

} // namespace sysy
