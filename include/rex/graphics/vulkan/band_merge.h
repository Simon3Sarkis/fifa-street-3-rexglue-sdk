#pragma once
/**
 * Predicated tiling, seen from the host: a scene that does not fit the 10 MB of EDRAM is drawn by the game once per band
 * of the picture, with the same command buffers and another window offset, and each band is resolved to its own rows of
 * the same texture. BandMerge recognises such a scene (vulkan_merge_bands) so that it can be drawn once into render
 * targets of the whole height, the draws of the later bands skipped, and each band's resolve given its own rows.
 *
 * Only decisions are made here, no host objects are touched. A scene is merged when the scene before it with the same
 * render targets was a clean set of bands: the same draws in every band, resolves only at the end of a band, and both
 * depth and color cleared by those resolves. Anything unexpected ends the merge; the caller then puts the current band's
 * rows back into the usual render targets and goes on the stock way.
 */

#include <algorithm>
#include <cstdint>
#include <vector>

namespace rex::graphics::vulkan {

class BandMerge {
 public:
  struct Key {
    uint32_t surface = 0;
    uint32_t color = 0;
    uint32_t depth = 0;
    bool operator==(const Key& other) const {
      return surface == other.surface && color == other.color && depth == other.depth;
    }
  };

  enum class Action {
    // As the game asks.
    kDraw,
    // Start drawing to the targets of the whole height (total_rows()), beginning with this draw.
    kBegin,
    // Already drawn with the first band.
    kSkip,
  };

  // Why the last scene was not a clean set of bands.
  enum class Reason {
    kNone,
    kOneBand,
    kOtherTargets,
    kDrawAfterCopy,
    kBandNotCleared,
    kDrawsDiffer,
    kDrawCount,
    kNotResolved,
    kSwap,
    kHost,
  };
  static const char* ReasonName(Reason reason) {
    static const char* const kNames[] = {"none",          "one band",     "other targets",
                                         "draw after copy", "band not cleared", "draws differ",
                                         "draw count",    "not resolved", "swap",
                                         "host"};
    return kNames[uint32_t(reason)];
  }

  struct Ended {
    // A scene has ended (its last_*() are those of this one).
    bool any = false;
    // A merge was running and has ended.
    bool merged = false;
    // The rows of the current band are still only in the merged targets.
    bool flush = false;
    uint32_t row_offset = 0;
    uint32_t rows = 0;
  };

  // bottom is the end of the scissor in the rows of the band (window offset applied).
  // may_begin: whether a scene of bands may begin here; allow: whether it may be merged.
  Action OnDraw(const Key& key, uint32_t row_offset, uint32_t bottom, uint64_t id, bool may_begin, bool allow,
                Ended& ended) {
    if (active_) {
      if (key == key_) {
        if (row_offset == row_offset_ && !copied_) {
          return Next(bottom, id);
        }
        if (copied_ && row_offset == row_offset_ + rows_) {
          if (band_ && next_ != ids_.size()) {
            Fail(Reason::kDrawCount);
          }
          if (!cleared_depth_ || !cleared_color_) {
            Fail(Reason::kBandNotCleared);
          }
          if (!band_) {
            first_band_rows_ = rows_;
          }
          ++band_;
          row_offset_ = row_offset;
          rows_ = 0;
          copied_ = cleared_depth_ = cleared_color_ = false;
          next_ = SIZE_MAX;
          return Next(bottom, id);
        }
        End(row_offset == row_offset_ ? Reason::kDrawAfterCopy : Reason::kOtherTargets, ended);
      } else {
        End(Reason::kOtherTargets, ended);
      }
    }
    if (row_offset || !may_begin) {
      return Action::kDraw;
    }
    // A scene may begin here.
    active_ = true;
    key_ = key;
    ids_.clear();
    band_ = 0;
    row_offset_ = 0;
    rows_ = 0;
    copied_ = cleared_depth_ = cleared_color_ = false;
    reason_ = Reason::kNone;
    merging_ = allow && plan_valid_ && plan_key_ == key && plan_first_id_ == id && plan_band_rows_ == bottom &&
               frame_ - plan_frame_ <= 1 && frame_ >= blocked_until_frame_;
    Next(bottom, id);
    return merging_ ? Action::kBegin : Action::kDraw;
  }

  // A resolve. Returns whether it has to read the merged targets, starting at row_offset.
  bool OnCopy(uint32_t surface, uint32_t row_offset, bool clears_depth, bool clears_color, Ended& ended) {
    if (!active_) {
      return false;
    }
    if (surface != key_.surface || row_offset != row_offset_) {
      End(Reason::kOtherTargets, ended);
      return false;
    }
    copied_ = true;
    cleared_depth_ |= clears_depth;
    cleared_color_ |= clears_color;
    return merging_;
  }

  void OnSwap(Ended& ended) {
    if (active_) {
      End(Reason::kSwap, ended);
    }
    ++frame_;
  }

  // The host could not go on with the merged targets and has already put the rows back.
  void HostFailed() {
    Fail(Reason::kHost);
    if (merging_) {
      merging_ = false;
      Block();
    }
  }

  bool active() const { return active_; }
  bool merging() const { return merging_; }
  // Draws of the current band so far, counted as in the first band.
  size_t position() const { return band_ ? next_ : ids_.size(); }
  uint32_t total_rows() const { return plan_total_rows_; }
  uint32_t band_rows() const { return plan_band_rows_; }
  uint32_t row_offset() const { return row_offset_; }
  uint32_t band() const { return band_; }
  uint64_t frame() const { return frame_; }

  uint64_t merged_scenes() const { return merged_scenes_; }
  uint64_t skipped_draws() const { return skipped_draws_; }
  uint64_t failed_scenes() const { return failed_scenes_; }
  // The last scene that ended, for logging.
  Reason last_reason() const { return last_reason_; }
  Reason last_end() const { return last_end_; }
  uint32_t last_bands() const { return last_bands_; }
  size_t last_draws() const { return last_draws_; }
  size_t last_position() const { return last_position_; }
  bool last_cleared_depth() const { return last_cleared_depth_; }
  bool last_cleared_color() const { return last_cleared_color_; }

 private:
  // The first band may begin with a few draws of its own (the clear of the first band).
  static constexpr size_t kMaxFirstBandExtraDraws = 8;

  Action Next(uint32_t bottom, uint64_t id) {
    rows_ = std::max(rows_, bottom);
    if (!band_) {
      ids_.push_back(id);
      return Action::kDraw;
    }
    if (next_ == SIZE_MAX) {
      next_ = 0;
      while (next_ < std::min(ids_.size(), kMaxFirstBandExtraDraws) && ids_[next_] != id) {
        ++next_;
      }
    }
    if (next_ >= ids_.size() || ids_[next_] != id) {
      Fail(Reason::kDrawsDiffer);
    } else {
      ++next_;
    }
    if (merging_) {
      ++skipped_draws_;
      return Action::kSkip;
    }
    return Action::kDraw;
  }

  void Fail(Reason reason) {
    if (reason_ == Reason::kNone) {
      reason_ = reason;
      failed_position_ = next_;
    }
  }

  void Block() {
    ++failed_scenes_;
    // Try again after a while, ever more rarely when it keeps failing.
    backoff_ = std::min(backoff_ ? backoff_ * 2 : 4u, 1024u);
    blocked_until_frame_ = frame_ + backoff_;
  }

  void End(Reason reason, Ended& ended) {
    if (!band_) {
      Fail(Reason::kOneBand);
    } else {
      if (!copied_) {
        Fail(Reason::kNotResolved);
      }
      if (next_ != ids_.size()) {
        Fail(Reason::kDrawCount);
      }
    }
    const bool clean = reason_ == Reason::kNone;
    ended.any = true;
    if (merging_) {
      ended.merged = true;
      ended.flush = !(copied_ && cleared_depth_ && cleared_color_);
      ended.row_offset = row_offset_;
      ended.rows = rows_;
      ++merged_scenes_;
      if (clean && row_offset_ + rows_ == plan_total_rows_) {
        if (++clean_scenes_ >= 600) {
          backoff_ = 0;
        }
      } else {
        clean_scenes_ = 0;
        plan_valid_ = false;
        Block();
      }
    }
    if (clean) {
      plan_valid_ = true;
      plan_key_ = key_;
      plan_first_id_ = ids_.front();
      plan_band_rows_ = first_band_rows_;
      plan_total_rows_ = row_offset_ + rows_;
      plan_frame_ = frame_;
    }
    last_reason_ = reason_;
    last_end_ = reason;
    last_bands_ = band_ + 1;
    last_draws_ = ids_.size();
    last_position_ = failed_position_;
    last_cleared_depth_ = cleared_depth_;
    last_cleared_color_ = cleared_color_;
    active_ = false;
    merging_ = false;
  }

  // The running scene.
  bool active_ = false;
  bool merging_ = false;
  Key key_;
  std::vector<uint64_t> ids_;
  uint32_t band_ = 0;
  uint32_t row_offset_ = 0;
  uint32_t rows_ = 0;
  size_t next_ = 0;
  bool copied_ = false;
  bool cleared_depth_ = false;
  bool cleared_color_ = false;
  Reason reason_ = Reason::kNone;
  size_t failed_position_ = 0;
  uint32_t first_band_rows_ = 0;

  // The last clean one.
  bool plan_valid_ = false;
  Key plan_key_;
  uint64_t plan_first_id_ = 0;
  uint32_t plan_band_rows_ = 0;
  uint32_t plan_total_rows_ = 0;
  uint64_t plan_frame_ = 0;

  uint64_t frame_ = 1;
  uint64_t blocked_until_frame_ = 0;
  uint32_t backoff_ = 0;
  uint32_t clean_scenes_ = 0;

  uint64_t merged_scenes_ = 0;
  uint64_t skipped_draws_ = 0;
  uint64_t failed_scenes_ = 0;
  Reason last_reason_ = Reason::kNone;
  Reason last_end_ = Reason::kNone;
  uint32_t last_bands_ = 0;
  size_t last_draws_ = 0;
  size_t last_position_ = 0;
  bool last_cleared_depth_ = false;
  bool last_cleared_color_ = false;
};

}  // namespace rex::graphics::vulkan
