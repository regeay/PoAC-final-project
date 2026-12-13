#include "frontend/Diagnostics.h"

#include <ostream>

namespace sysy {

void Diagnostics::error(int line, int column, const std::string &message) {
  ++errors_;
  out_ << filename_ << ":" << line << ":" << column << ": error: " << message
       << '\n';
}

} // namespace sysy
