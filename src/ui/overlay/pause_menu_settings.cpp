/**
 * @file        ui/overlay/pause_menu_settings.cpp
 *
 * @brief       The pause menu's PC settings: the SDK's (SettingsModel) and the port's own rows and
 *              keys, all held back until Apply.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <toml++/toml.hpp>

#include <rex/cvar.h>
#include <rex/input/active_device.h>
#include <rex/logging.h>
#include <rex/ui/overlay/launcher_overlay.h>
#include <rex/ui/overlay/pause_menu.h>

#include "pause_menu_pending.h"

namespace rex::ui {

namespace {

// "R,Z" -> "R / Z", with the names players read.
std::string BindLabel(const std::string& bind) {
  std::string out;
  for (size_t start = 0; start <= bind.size();) {
    const size_t comma = std::min(bind.find(',', start), bind.size());
    if (const std::string label = rex::input::KeyLabel(bind.substr(start, comma - start));
        !label.empty()) {
      out += (out.empty() ? "" : " / ") + label;
    }
    start = comma + 1;
  }
  return out;
}

// "1" and "1.0", "true" and "1" are the same setting.
bool SameValue(const std::string& a, const std::string& b) {
  if (a == b) {
    return true;
  }
  auto number = [](const std::string& s, double& out) {
    if (s == "true" || s == "false") {
      out = s == "true" ? 1.0 : 0.0;
      return true;
    }
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return !s.empty() && end == s.c_str() + s.size();
  };
  double x = 0.0, y = 0.0;
  return number(a, x) && number(b, y) && std::abs(x - y) < 1e-6;
}

// The shipped settings file's values by name, whatever table they are in.
std::map<std::string, std::string> ReadSettingsFile(const std::filesystem::path& path) {
  std::map<std::string, std::string> values;
  std::error_code ec;
  if (path.empty() || !std::filesystem::exists(path, ec)) {
    return values;
  }
  auto read = [&](const toml::table& table, auto& self) -> void {
    for (const auto& [key, node] : table) {
      std::string value;
      if (const auto* sub = node.as_table()) {
        self(*sub, self);
        continue;
      } else if (const auto* b = node.as_boolean()) {
        value = b->get() ? "true" : "false";
      } else if (const auto* str = node.as_string()) {
        value = str->get();
      } else if (const auto* i = node.as_integer()) {
        value = std::to_string(i->get());
      } else if (const auto* f = node.as_floating_point()) {
        value = fmt::format("{}", f->get());
      } else {
        continue;
      }
      values.emplace(std::string(key.str()), std::move(value));
    }
  };
  try {
    std::ifstream file(path, std::ios::binary);
    read(toml::parse(file), read);
  } catch (const toml::parse_error& e) {
    REXLOG_WARN("Pause menu: the shipped settings are unreadable ({})", e.description());
  }
  return values;
}

class ModelSettings : public PauseMenuSettings {
 public:
  ModelSettings(SettingsModel* model, PauseMenuExtras extras)
      : has_model_(model != nullptr), model_(model), extras_(std::move(extras)) {}

  std::vector<Row> Rows() override {
    std::vector<Row> rows;
    if (has_model_) {
      std::vector<SettingsModel::Row> from_model = model_.Rows();
      for (SettingsModel::Row& from : from_model) {
        if (std::find(extras_.hide.begin(), extras_.hide.end(), from.key) != extras_.hide.end()) {
          continue;
        }
        Row row;
        row.key = std::move(from.key);
        row.page = std::move(from.page);
        row.label = std::move(from.label);
        row.help = std::move(from.help);
        row.restart = from.restart;
        row.choices = std::move(from.choices);
        row.index = from.index;
        rows.push_back(std::move(row));
      }
    }
    for (const PauseMenuExtras::CvarRow& from : extras_.rows) {
      Row row;
      row.key = from.cvar;
      row.page = from.page;
      row.label = from.label;
      row.help = from.help;
      row.restart = from.restart;
      row.choices = from.choices;
      const std::string value = Value(from.cvar);
      const auto it = std::find_if(from.values.begin(), from.values.end(),
                                   [&](const std::string& v) { return SameValue(v, value); });
      if (it != from.values.end()) {
        row.index = int(it - from.values.begin());
      } else {
        // Set by hand to something not offered: shown as it is, first.
        row.choices.insert(row.choices.begin(), value);
      }
      rows.push_back(std::move(row));
    }
    for (const PauseMenuExtras::KeyRow& from : extras_.keys) {
      Row row;
      row.key = from.cvar;
      row.page = extras_.keys_page;
      row.label = from.action;
      row.help = extras_.keys_help;
      row.is_key = true;
      row.choices = {BindLabel(Value(from.cvar))};
      rows.push_back(std::move(row));
    }
    return rows;
  }

  void Hold(bool hold) override {
    pending_.clear();
    if (has_model_) {
      model_.Hold(hold);
    }
  }

  void Choose(std::string_view key, int index) override {
    const PauseMenuExtras::CvarRow* row = FindRow(key);
    if (!row) {
      if (has_model_) {
        model_.Choose(key, index);
      }
      return;
    }
    // A value that isn't offered is one more choice, in front (see Rows).
    const std::string value = Value(row->cvar);
    if (std::none_of(row->values.begin(), row->values.end(),
                     [&](const std::string& v) { return SameValue(v, value); })) {
      --index;
    }
    if (index >= 0 && index < int(row->values.size())) {
      Set(row->cvar, row->values[size_t(index)]);
    }
  }

  void ChooseKey(std::string_view key, std::string_view bind) override {
    Set(std::string(key), std::string(bind));
  }

  bool HasPendingChanges() override {
    return !pending_.empty() || (has_model_ && model_.HasChanges());
  }

  void Apply() override {
    std::vector<std::string_view> names;
    for (const auto& [name, value] : pending_) {
      if (!rex::cvar::SetFlagByName(name, value)) {
        REXLOG_WARN("Pause menu: {} doesn't take \"{}\"", name, value);
      }
      names.push_back(name);
    }
    if (!names.empty() && !extras_.settings_path.empty()) {
      rex::cvar::SaveConfigValues(extras_.settings_path, names);
    }
    pending_.clear();
    if (has_model_) {
      model_.Apply();
    }
  }

  void Revert() override {
    pending_.clear();
    if (has_model_) {
      model_.Revert();
    }
  }

  bool HasDefaults() override { return true; }
  void RestoreDefaults() override {
    if (has_model_) {
      model_.RestoreDefaults();
    }
    const std::map<std::string, std::string> shipped = ReadSettingsFile(extras_.defaults_path);
    auto restore = [&](const std::string& name) {
      if (const auto it = shipped.find(name); it != shipped.end()) {
        Set(name, it->second);
      } else if (const auto* info = rex::cvar::GetFlagInfo(name)) {
        Set(name, info->default_value);
      }
    };
    for (const auto& row : extras_.rows) {
      restore(row.cvar);
    }
    for (const auto& key : extras_.keys) {
      restore(key.cvar);
    }
  }

 private:
  const PauseMenuExtras::CvarRow* FindRow(std::string_view key) const {
    const auto it = std::find_if(extras_.rows.begin(), extras_.rows.end(),
                                 [&](const auto& row) { return row.cvar == key; });
    return it != extras_.rows.end() ? &*it : nullptr;
  }
  std::string Value(const std::string& cvar) const {
    const auto it = pending_.find(cvar);
    return it != pending_.end() ? it->second : rex::cvar::GetFlagByName(cvar);
  }
  void Set(const std::string& cvar, const std::string& value) {
    if (SameValue(value, rex::cvar::GetFlagByName(cvar))) {
      pending_.erase(cvar);
    } else {
      pending_[cvar] = value;
    }
  }

  bool has_model_;
  pause_menu::PendingModel<SettingsModel> model_;
  PauseMenuExtras extras_;
  std::map<std::string, std::string> pending_;  // cvar: value, until Apply
};

}  // namespace

std::unique_ptr<PauseMenuSettings> MakePauseMenuSettings(SettingsModel* model,
                                                         PauseMenuExtras extras) {
  return std::make_unique<ModelSettings>(model, std::move(extras));
}

}  // namespace rex::ui
