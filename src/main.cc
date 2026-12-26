// SPDX-License-Identifier: AGPL-3.0-or-later
#include <string>
#include <vector>

#include "clangd_ready/cli.hh"

int main(int argc, char** argv) {
  return cr::cli::main(std::vector<std::string>(argv + 1, argv + argc));
}
