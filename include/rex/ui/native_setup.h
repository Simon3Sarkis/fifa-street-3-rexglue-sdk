/**
 * @file        rex/ui/native_setup.h
 * @brief       A small native setup window for a recompiled game (Windows): asks for the player's disc
 *              images and an install folder, runs the game's install steps behind one progress bar,
 *              makes the shortcuts and ends with Play. No settings: those live in the game.
 *
 * The game supplies its name, the discs it asks for (with the recommended dump), a check per disc
 * (refuse another game or version before anything is copied) and its install steps. Helpers below do
 * the common work: extract a disc image, run a child program that writes a progress file, make an
 * .ico from an image of the game's own files, shortcuts, free space.
 *
 * Look: Windows 11 (Fluent) colours and type, following the system's light/dark setting and accent
 * colour; Mica behind the window where the system has it.
 *
 * Test switches (category "Setup"): setup_shortcut_folder (shortcuts go there instead of the desktop
 * and Start menu), setup_test_choices (fill the page and press Install), setup_test_snap_dir (save
 * each page as a PNG, drawn by the window itself), setup_test_theme (light / dark).
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace rex::ui::setup {

// A disc the window asks for.
struct DiscSlot {
  std::string label;             // "Disc 1 (Play Disc)"
  std::string recommended;       // file name of the dump the port was made from
  uint64_t recommended_size = 0;  // its size in bytes (0 = not shown)
  std::string recommended_sha1;  // its SHA-1 (empty = not shown)
  bool optional = false;
  std::string missing_note;      // shown for an optional disc that isn't given
  // A "Folder..." button next to "Browse...": an extracted game folder instead of a disc image
  // (check_disc gets the folder; checked the same way).
  bool folder_ok = false;
};

struct DiscCheck {
  bool ok = false;
  std::string message;
  // ok but worth a word (amber sign), e.g. "another dump than the recommended one: not tested".
  bool warn = false;
};

// What a step sees while it runs (on the install thread).
class StepContext {
 public:
  virtual ~StepContext() = default;
  virtual void Progress(double fraction) = 0;  // 0..1 within the step
  virtual void Detail(std::string text) = 0;   // the small line under the bar
  virtual bool Cancelled() const = 0;
};

struct Step {
  std::string label;  // "Extracting Disc 1"
  double weight = 1;  // its share of the bar
  // Returns an empty string when done, else the message shown to the player.
  std::function<std::string(StepContext&)> run;
};

struct Choices {
  std::vector<std::filesystem::path> discs;  // one per slot; empty = not given
  std::filesystem::path install_dir;
  bool desktop_shortcut = true;
  bool start_menu_shortcut = true;
};

struct Options {
  std::string game_name;     // "Forza Motorsport 3"
  std::string window_title;  // default: game_name + " Setup"
  std::string intro;         // one line under the name
  std::vector<DiscSlot> discs;
  // Checks a disc the player picked (slot index, path).
  std::function<DiscCheck(size_t, const std::filesystem::path&)> check_disc;
  // Optional: the game's own picture from a disc that checked out (slot, path): PNG bytes, e.g. the
  // dashboard tile. Shown next to the game's name and used as the window's (title bar and taskbar)
  // icon. Nothing is shipped: until a disc is given the window has the program's own icon.
  std::function<std::vector<uint8_t>(size_t, const std::filesystem::path&)> disc_art;
  // Optional: the same picture known from the start (an installed copy's update window).
  std::vector<uint8_t> art;
  // Optional: once a disc is picked, other slots' discs found next to it (empty = none).
  std::function<std::filesystem::path(size_t, const std::filesystem::path&)> find_disc;
  std::filesystem::path default_install_dir;  // default: %LOCALAPPDATA%\Programs\<game_name>
  // Bytes the install needs (shown and checked against the free space); 0 = unknown.
  std::function<uint64_t(const Choices&)> space_needed;
  // The steps, made when the player presses Install.
  std::function<std::vector<Step>(const Choices&)> make_steps;
  std::string done_text;  // under "<game> is installed"
  // Update mode: no questions, the steps of `preset` run at once (a new port version, a new graphics
  // driver).
  bool run_at_once = false;
  // Done: close with kPlay at once (no Done page, no click), e.g. after a shader update at launch.
  bool play_when_done = false;
  // Install where the program is (preset.install_dir), with no folder choice and no shortcuts: a copy that
  // another program manages (RecompLauncher: RECOMPLAUNCHER set), which may not be copied elsewhere.
  bool in_place = false;
  Choices preset;
};

enum class Outcome { kPlay, kClosed, kUnavailable };

// Shows the window and returns when it closes. *chosen gets the choices that were installed.
// kUnavailable on platforms without the window (the caller falls back to its own way).
Outcome Run(const Options& options, Choices* chosen);

// ---- Helpers for steps ----

// Bytes of every file in a disc image (0 if it can't be read).
uint64_t DiscImageBytes(const std::filesystem::path& image);

// Extracts every file of a disc image into dest (files already there with the right size are
// kept, so a stopped install resumes). Progress by bytes. Returns an error message or "".
std::string ExtractDiscImage(const std::filesystem::path& image, const std::filesystem::path& dest,
                             StepContext& ctx);

// Copies the files of from (top level, plus the folders named in dirs; "*" = every folder) into to,
// skipping names in skip (case-insensitive; "*.ext" matches an extension). Files already there with
// the same size are kept (a stopped install resumes). Returns an error message or "".
std::string CopyFolder(const std::filesystem::path& from, const std::filesystem::path& to,
                       const std::vector<std::string>& dirs, const std::vector<std::string>& skip,
                       StepContext& ctx);

// Runs a program (no console window) and waits. Every 100 ms on_poll is called (read a progress
// file there). Cancel stops it. Returns an error message or "".
std::string RunProgram(const std::filesystem::path& exe, const std::vector<std::string>& args,
                       const std::filesystem::path& work_dir, StepContext& ctx,
                       const std::function<void()>& on_poll);

// Makes a multi-size .ico (16..256 px) from an RGBA image: cropped to its visible pixels, centred
// on a square, resized with Lanczos. Returns false on failure.
bool WriteIcon(const std::vector<uint8_t>& rgba, int width, int height,
               const std::filesystem::path& ico);

// A shortcut (.lnk). Returns an error message or "".
std::string MakeShortcut(const std::filesystem::path& lnk, const std::filesystem::path& target,
                         const std::filesystem::path& icon, const std::string& description);

// Where the shortcuts go: the desktop and the Start menu's Programs folder, or both
// setup_shortcut_folder when it is set (tests).
std::filesystem::path DesktopFolder();
std::filesystem::path StartMenuFolder();

// Free bytes on the drive of path (or of its nearest existing parent).
uint64_t FreeSpace(const std::filesystem::path& path);

// Sets a window's icon (HWND) from an .ico file: title bar and taskbar.
void ApplyWindowIcon(void* native_window, const std::filesystem::path& ico);

// "7.30 GB"
std::string FormatBytes(uint64_t bytes);

// The graphics card the Vulkan backend picks (the vulkan_device setting, else the discrete GPU first, as
// the SDK's VulkanProvider) as one line: vendor and device IDs, driver version, pipeline cache UUID and
// name. Its driver-side pipelines are only valid for this line: save it with the prepared shaders and
// compare it at each start. Empty if Vulkan isn't there.
std::string GpuFingerprint();

}  // namespace rex::ui::setup
