// SPDX-License-Identifier: AGPL-3.0-or-later
// Command line: up, ensure, check, status, doctor, diagnose (port of builddb/cli.py).
#pragma once
#include <string>
#include <vector>

namespace cr::cli {
int main(const std::vector<std::string>& args);
}
