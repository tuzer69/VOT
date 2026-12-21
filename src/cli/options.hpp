#pragma once

#include <map>
#include <string>
#include <vector>

#include "../jobs/batch.hpp"

namespace vot::cli {

extern const char kUsage[];

struct Options {
  std::vector<std::string> positionals;
  std::map<std::string, std::string> values;
  bool help = false;

  const std::string* value(const char* name) const;
  jobs::BatchRequest request() const;
};

Options parse(const std::vector<std::string>& args);
std::string resolve_proxy(const std::string* option);

}  // namespace vot::cli
