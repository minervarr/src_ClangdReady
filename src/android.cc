// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/android.hh"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <set>

#include "clangd_ready/ui.hh"
#include "clangd_ready/util.hh"

namespace cr::android {
namespace {

bool valid_ndk(const std::string& p) {
  return util::is_file(p + "/build/cmake/android-legacy.toolchain.cmake") &&
         util::is_file(p + "/toolchains/llvm/prebuilt/linux-x86_64/bin/clang++");
}

std::string ndk_version(const std::string& p) {
  if (auto text = util::read_file(p + "/source.properties")) {
    std::size_t pos = 0;
    while (pos < text->size()) {
      std::size_t nl = text->find('\n', pos);
      std::string line = text->substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
      if (util::starts_with(line, "Pkg.Revision")) {
        auto eq = line.find('=');
        if (eq != std::string::npos) return util::strip(line.substr(eq + 1));
      }
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
  }
  return util::name(p);
}

// sorted(iterdir(), reverse=True), directories only
std::vector<std::string> sorted_subdirs_desc(const std::string& base) {
  std::vector<std::string> names = util::list_dir(base), out;
  std::sort(names.begin(), names.end(), std::greater<>());
  for (const auto& n : names)
    if (util::is_dir(base + "/" + n)) out.push_back(base + "/" + n);
  return out;
}

std::optional<std::string> find_sibling_vk_canvas(const AndroidProject& project) {
  std::string parent = util::parent(project.root);
  for (const char* n : {"vk_canvas", "Vk_Canvas_Lb_LAW"}) {
    std::string candidate = parent + "/" + n;
    if (util::is_file(candidate + "/core/CMakeLists.txt")) return candidate;
  }
  return std::nullopt;
}

std::string android_platform(const AndroidProject& project) {
  std::string name = project.name;
  if (util::ends_with(name, "archive_engine/platform/android")) return "30";
  if (util::ends_with(name, "audio_engine/platform/android")) return "26";
  if (util::ends_with(name, "android") && !util::contains(name, "framework")) return "26";
  if (util::contains(name, "vulkan_font_engine")) return "26";
  return "24";
}

bool matrix_soxr_patch_applied(const std::string& top) {
  std::string soxr = top + "/third_party/soxr", patch = top + "/patches/soxr-modern-cmake.patch";
  if (!util::is_dir(soxr) || !util::is_file(patch)) return true;
  return util::run({"git", "-C", soxr, "apply", "--reverse", "--check", patch}, "", false, false, 15).ok();
}

bool ensure_whisper_generated_header(const std::string& top) {
  std::string target = top + "/build/linux/generated/ui_min_text_size.gen.h";
  if (util::is_file(target)) return true;
  for (const char* c : {"/build/linux-debug/generated/ui_min_text_size.gen.h",
                        "/build/linux_native/generated/ui_min_text_size.gen.h"}) {
    std::string candidate = top + c;
    if (util::is_file(candidate)) {
      util::make_dirs(util::parent(target));
      std::error_code ec;
      std::filesystem::copy_file(candidate, target, std::filesystem::copy_options::overwrite_existing, ec);
      ui::warn("copied generated header " + candidate + " -> " + target);
      return true;
    }
  }
  return false;
}

bool audio_engine_ready(const AndroidProject& project) {
  // platform/android/src/main/cpp -> audio_engine root is four levels up (parents[3])
  std::string engine = project.root;
  auto count = util::parts(project.root).size();
  if (count > 4) for (int i = 0; i < 4; ++i) engine = util::parent(engine);
  return util::is_file(engine + "/third_party/mpg123/src/libmpg123/libmpg123.c") &&
         util::is_file(engine + "/third_party/lame/libmp3lame/lame.c");
}

}  // namespace

NdkInfo detect_ndk(const std::optional<std::string>& explicit_path) {
  std::vector<std::string> candidates;
  if (explicit_path) candidates.push_back(*explicit_path);
  for (const char* env : {"ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "NDK_HOME", "NDK_ROOT"}) {
    const char* v = std::getenv(env);
    if (v && *v) candidates.push_back(v);
  }
  for (const char* env : {"ANDROID_HOME", "ANDROID_SDK_ROOT"}) {
    const char* v = std::getenv(env);
    if (v && *v) {
      std::string ndk_root = std::string(v) + "/ndk";
      if (util::is_dir(ndk_root))
        for (auto& c : sorted_subdirs_desc(ndk_root)) candidates.push_back(c);
    }
  }
  std::string home = util::expanduser("~");
  for (const std::string& base : {home + "/Android/Sdk/ndk", std::string("/opt/android-sdk/ndk")})
    if (util::is_dir(base))
      for (auto& c : sorted_subdirs_desc(base)) candidates.push_back(c);
  for (const char* c : {"/opt/android-ndk", "/usr/lib/android-ndk", "/usr/local/android-ndk"}) candidates.push_back(c);

  NdkInfo info;
  std::set<std::string> seen;
  for (const auto& candidate : candidates) {
    std::string resolved = util::resolve(util::expanduser(candidate));
    if (!seen.insert(resolved).second) continue;
    info.checked.push_back(resolved);
    if (valid_ndk(resolved)) {
      info.path = resolved;
      info.version = ndk_version(resolved);
      return info;
    }
  }
  return info;
}

std::optional<Recipe> build_recipe(const AndroidProject& project, const NdkInfo& ndk, const std::string& cache_dir) {
  const std::string& ndk_path = *ndk.path;
  const std::string& name = project.name;
  std::string build_dir = cache_dir + "/builds/android-" + util::slugify(name);
  std::vector<std::string> args = {
      "-DCMAKE_TOOLCHAIN_FILE=" + ndk_path + "/build/cmake/android-legacy.toolchain.cmake",
      "-DANDROID_NDK=" + ndk_path,
      "-DANDROID_ABI=arm64-v8a",
      "-DANDROID_PLATFORM=android-" + android_platform(project),
      "-DANDROID_STL=c++_shared",
      "-DCMAKE_BUILD_TYPE=Release",
      "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
      "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
  };
  if (util::contains(name, "app_shell")) {
    args.push_back("-DAPP_SHELL_NATIVE_APP_GLUE_DIR=" + ndk_path + "/sources/android/native_app_glue");
    if (auto sibling = find_sibling_vk_canvas(project)) args.push_back("-DVK_CANVAS_DIR=" + *sibling);
  }
  if (util::contains(name, "vk_canvas") || util::contains(name, "vulkan_font_engine") || util::ends_with(name, "/android")) {
    args.push_back("-DVCE_SLANGC=/opt/shader-slang/bin/slangc");
    args.push_back("-DVFE_SLANGC=/opt/shader-slang/bin/slangc");
  }
  auto skipped = [&](const std::string& note) { return Recipe{project, build_dir, args, note}; };
  if (util::contains(name, "audio_engine") && !audio_engine_ready(project))
    return skipped("skipped: audio_engine mpg123/lame are not initialised");
  if (util::ends_with(name, "android") && util::contains(project.root, "Matrix_Player") &&
      !matrix_soxr_patch_applied(project.top_level))
    return skipped("skipped: Matrix soxr patch is not applied (would modify the submodule)");
  if (util::ends_with(name, "android") && util::contains(project.root, "whisper_ui_cpp") &&
      !ensure_whisper_generated_header(project.top_level))
    return skipped("skipped: missing build/linux/generated/ui_min_text_size.gen.h");
  return Recipe{project, build_dir, args, ""};
}

cmake::Outcome configure(const Recipe& recipe, bool dry_run, bool verbose) {
  cmake::Outcome out;
  if (util::starts_with(recipe.note, "skipped")) {
    out.result.args = {"cmake"};
    out.result.err = recipe.note;
    return out;
  }
  std::vector<std::string> command{"cmake", "-S", recipe.project.cmake_root, "-B", recipe.build_dir};
  command.insert(command.end(), recipe.args.begin(), recipe.args.end());
  out.result = util::run(command, "", dry_run, verbose, util::configure_timeout_seconds());
  std::string db = recipe.build_dir + "/compile_commands.json";
  if (out.result.ok() && util::is_file(db)) {
    DbSource s;
    s.path = db;
    s.project_root = recipe.project.cmake_root;
    s.build_dir = recipe.build_dir;
    s.method = "android-cmake";
    s.kind = "android";
    s.mtime = util::mtime_of(db);
    out.source = std::move(s);
  }
  return out;
}

}  // namespace cr::android
