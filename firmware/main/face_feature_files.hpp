#pragma once

#include "member_roster.hpp"

#include <utility>
#include <vector>

namespace attendance {

struct RecognitionDetail {
    std::uint32_t top_key = 0;
    float top_score = 0.0f;
    std::uint32_t second_key = 0;
    float second_score = 0.0f;
};

class FaceFeatureFiles final : public MemberFaceStore {
public:
    static constexpr std::size_t max_gallery_extras = 9;
    static constexpr float cross_camera_threshold = 0.45f;
    static constexpr float homologous_threshold = 0.50f;
    static constexpr float live_upgrade_min_score = 0.60f;
    static constexpr float min_member_margin = 0.06f;

    FaceFeatureFiles(MemberRoster &roster, std::string path_prefix) : roster_(roster), prefix_(std::move(path_prefix)) {}

    // Publish an inactive bank first. The previous feature remains usable until the roster commit.
    bool enroll(std::uint32_t member_key, const float *feature, std::size_t length);
    bool add_gallery_angle(std::uint32_t member_key, const float *feature, std::size_t length);
    bool learn_live_sample(std::uint32_t member_key, const float *feature, std::size_t length, float matched_score);
    std::size_t clear_all_galleries();
    std::optional<FaceObservation> recognize(const float *feature, std::size_t length,
                                             RecognitionDetail *detail = nullptr) const;
    bool erase_member_face(std::uint32_t member_key) override;
    void invalidate_cache() const;
    std::size_t cached_count() const { return cache_.size(); }
    std::size_t template_count(std::uint32_t member_key) const;

private:
    struct CachedFeature {
        std::uint32_t key = 0;
        std::uint32_t face_id = 0;
        FaceBank bank = FaceBank::none;
        std::vector<float> primary;
        std::vector<std::vector<float>> gallery;
        std::size_t next_slot = 0;
    };

    bool ensure_cache(std::size_t length) const;
    bool save_gallery_sample(std::uint32_t member_key, const float *feature, std::size_t length, bool enforce_diversity);
    std::string path(std::uint32_t face_id, FaceBank bank) const;
    std::string gallery_path(std::uint32_t face_id, std::size_t slot) const;
    void erase_gallery(std::uint32_t face_id) const;
    static bool erase(const std::string &file);

    MemberRoster &roster_;
    const std::string prefix_;
    mutable std::vector<CachedFeature> cache_;
    mutable bool cache_ready_ = false;
};

} // namespace attendance
