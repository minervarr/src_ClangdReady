// SPDX-License-Identifier: AGPL-3.0-or-later
// Small terminal helpers (port of builddb/ui.py).
#pragma once
#include <string>
#include <vector>

namespace cr::ui {
void info(const std::string& message);
void step(const std::string& message);
void ok(const std::string& message);
void warn(const std::string& message);
void error(const std::string& message);
std::string table(const std::vector<std::string>& headers, const std::vector<std::vector<std::string>>& rows);
}  // namespace cr::ui
