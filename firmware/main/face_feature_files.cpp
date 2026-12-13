#include "face_feature_files.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>

namespace attendance {
namespace {
constexpr std::uint32_t format_marker = 0x41544631; // ATF1
constexpr std::size_t max_feature_length = 4096;
constexpr float live_diversity_max_score = 0.88f;

float dot_similarity(const float *a, const float *b, std::size_t length)
{
    float similarity = 0;
    for (std::size_t i = 0; i < length; ++i) {
        similarity += a[i] * b[i];
    }
    return similarity;
}

bool write_feature_file(const std::string &target, std::uint32_t face_id, const float *feature, std::size_t length);

std::uint32_t fingerprint(const float *values, std::size_t length)
{
    const auto *bytes = reinterpret_cast<const unsigned char *>(values);
    std::uint32_t value = 2166136261u;
    for (std::size_t i = 0; i < length * sizeof(float); ++i) {
        value = (value ^ bytes[i]) * 16777619u;
    }
    return value;
}

bool valid_features(const float *feature, std::size_t length)
{
    if (!feature || length == 0 || length > max_feature_length) {
        return false;
    }
    float norm = 0;
    for (std::size_t i = 0; i < length; ++i) {
        norm += feature[i] * feature[i];
    }
    return std::isfinite(norm) && norm >= 0.95f && norm <= 1.05f;
}

bool load_features(const std::string &path, const RosterMember &entry, std::vector<float> &feature)
{
    auto *file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return false;
    }
    std::array<std::uint32_t, 4> header{};
    const bool read = std::fread(header.data(), sizeof(header[0]), header.size(), file) == header.size()
        && header[0] == format_marker && header[1] == entry.face_id && header[2] == feature.size()
        && std::fread(feature.data(), sizeof(float), feature.size(), file) == feature.size()
        && std::fgetc(file) == EOF && !std::ferror(file);
    std::fclose(file);
    return read && header[3] == fingerprint(feature.data(), feature.size()) && valid_features(feature.data(), feature.size());
}
bool write_feature_file(const std::string &target, std::uint32_t face_id, const float *feature, std::size_t length)
{
    auto *file = std::fopen(target.c_str(), "wb");
    if (!file) {
        return false;
    }
    const std::array<std::uint32_t, 4> header{format_marker, face_id, static_cast<std::uint32_t>(length),
                                             fingerprint(feature, length)};
    const bool wrote = std::fwrite(header.data(), sizeof(header[0]), header.size(), file) == header.size()
        && std::fwrite(feature, sizeof(float), length, file) == length;
    const bool closed = std::fclose(file) == 0;
    return wrote && closed;
}
}

std::string FaceFeatureFiles::path(std::uint32_t face_id, FaceBank bank) const
{
    return prefix_ + std::to_string(face_id) + (bank == FaceBank::first ? "-a" : "-b");
}

std::string FaceFeatureFiles::gallery_path(std::uint32_t face_id, std::size_t slot) const
{
    return prefix_ + std::to_string(face_id) + "-g" + std::to_string(slot + 1);
}

void FaceFeatureFiles::erase_gallery(std::uint32_t face_id) const
{
    for (std::size_t slot = 0; slot < max_gallery_extras; ++slot) {
        (void)erase(gallery_path(face_id, slot));
    }
}

bool FaceFeatureFiles::erase(const std::string &file)
{
    return std::remove(file.c_str()) == 0 || errno == ENOENT;
}

bool FaceFeatureFiles::enroll(std::uint32_t key, const float *feature, std::size_t length)
{
    const auto *entry = roster_.find(key);
    if (!entry || entry->state == MemberState::removal_pending || !valid_features(feature, length)) {
        return false;
    }
    const auto face_id = entry->face_id;
    const auto old_bank = entry->bank;
    const auto bank = old_bank == FaceBank::first ? FaceBank::second : FaceBank::first;
    if (!write_feature_file(path(face_id, bank), face_id, feature, length)) {
        return false;
    }
    invalidate_cache();
    std::vector<float> verified(length);
    const bool activated = load_features(path(face_id, bank), *entry, verified) && roster_.activate_face(key, bank);
    if (activated) {
        erase_gallery(face_id);
    }
    return activated;
}

void FaceFeatureFiles::invalidate_cache() const
{
    cache_.clear();
    cache_ready_ = false;
}

std::size_t FaceFeatureFiles::template_count(std::uint32_t member_key) const
{
    for (const auto &cached : cache_) {
        if (cached.key == member_key) {
            return (cached.primary.empty() ? 0 : 1) + cached.gallery.size();
        }
    }
    return 0;
}

bool FaceFeatureFiles::ensure_cache(std::size_t length) const
{
    if (!roster_.healthy()) {
        invalidate_cache();
        return false;
    }
    const auto &entries = roster_.entries();
    if (cache_ready_) {
        std::size_t idx = 0;
        bool up_to_date = true;
        for (const auto &entry : entries) {
            if (entry.state != MemberState::active || entry.bank == FaceBank::none) {
                continue;
            }
            if (idx >= cache_.size() || cache_[idx].key != entry.key || cache_[idx].face_id != entry.face_id
                || cache_[idx].bank != entry.bank || cache_[idx].primary.size() != length) {
                up_to_date = false;
                break;
            }
            ++idx;
        }
        if (up_to_date && idx == cache_.size()) {
            return true;
        }
    }

    std::vector<CachedFeature> refreshed;
    refreshed.reserve(entries.size());
    for (const auto &entry : entries) {
        if (entry.state != MemberState::active || entry.bank == FaceBank::none) {
            continue;
        }
        CachedFeature item{entry.key, entry.face_id, entry.bank, {}, {}, 0};
        bool reused = false;
        if (cache_ready_) {
            for (auto &existing : cache_) {
                if (existing.key == entry.key && existing.face_id == entry.face_id
                    && existing.bank == entry.bank && existing.primary.size() == length) {
                    item.primary = std::move(existing.primary);
                    item.gallery = std::move(existing.gallery);
                    item.next_slot = existing.next_slot;
                    reused = true;
                    break;
                }
            }
        }
        if (!reused) {
            item.primary.resize(length);
            if (!load_features(path(entry.face_id, entry.bank), entry, item.primary)) {
                invalidate_cache();
                return false;
            }
            for (std::size_t slot = 0; slot < max_gallery_extras; ++slot) {
                std::vector<float> extra(length);
                if (load_features(gallery_path(entry.face_id, slot), entry, extra)) {
                    item.gallery.push_back(std::move(extra));
                }
            }
        }
        refreshed.push_back(std::move(item));
    }
    cache_ = std::move(refreshed);
    cache_ready_ = true;
    return true;
}

bool FaceFeatureFiles::save_gallery_sample(std::uint32_t member_key, const float *feature, std::size_t length,
                                           bool enforce_diversity)
{
    const auto *entry = roster_.find(member_key);
    if (!entry || entry->state != MemberState::active || entry->bank == FaceBank::none
        || !valid_features(feature, length) || !ensure_cache(length)) {
        return false;
    }
    CachedFeature *target = nullptr;
    for (auto &cached : cache_) {
        if (cached.key == member_key) {
            target = &cached;
            break;
        }
    }
    if (!target) {
        return false;
    }
    if (enforce_diversity && target->gallery.size() >= max_gallery_extras) {
        float best_gallery = -1.0f;
        for (const auto &tmpl : target->gallery) {
            best_gallery = std::max(best_gallery, dot_similarity(feature, tmpl.data(), length));
        }
        if (best_gallery >= live_diversity_max_score) {
            return false;
        }
    }
    const std::size_t slot = target->gallery.size() < max_gallery_extras
        ? target->gallery.size()
        : (target->next_slot++ % max_gallery_extras);
    const std::string file = gallery_path(entry->face_id, slot);
    if (!write_feature_file(file, entry->face_id, feature, length)) {
        return false;
    }
    std::vector<float> verified(length);
    if (!load_features(file, *entry, verified)) {
        (void)erase(file);
        return false;
    }
    if (slot < target->gallery.size()) {
        target->gallery[slot] = std::move(verified);
    } else {
        target->gallery.push_back(std::move(verified));
    }
    return true;
}

bool FaceFeatureFiles::add_gallery_angle(std::uint32_t member_key, const float *feature, std::size_t length)
{
    const auto *entry = roster_.find(member_key);
    if (!entry || entry->state == MemberState::removal_pending || !valid_features(feature, length)) {
        return false;
    }
    if (entry->bank == FaceBank::none) {
        return enroll(member_key, feature, length);
    }
    return save_gallery_sample(member_key, feature, length, false);
}

bool FaceFeatureFiles::learn_live_sample(std::uint32_t member_key, const float *feature, std::size_t length,
                                         float matched_score)
{
    if (matched_score < live_upgrade_min_score) {
        return false;
    }
    return save_gallery_sample(member_key, feature, length, true);
}

std::size_t FaceFeatureFiles::clear_all_galleries()
{
    invalidate_cache();
    if (!roster_.healthy()) {
        return 0;
    }
    std::size_t count = 0;
    for (const auto &entry : roster_.entries()) {
        if (entry.face_id != 0) {
            erase_gallery(entry.face_id);
            ++count;
        }
    }
    return count;
}

std::optional<FaceObservation> FaceFeatureFiles::recognize(const float *feature, std::size_t length,
                                                         RecognitionDetail *detail) const
{
    if (detail) {
        *detail = {};
    }
    if (!valid_features(feature, length) || !ensure_cache(length)) {
        return std::nullopt;
    }
    float top_score = -1.0f;
    float second_score = -1.0f;
    std::uint32_t top_key = 0;
    std::uint32_t second_key = 0;
    std::uint32_t top_face = 0;
    float top_threshold = homologous_threshold;
    bool tied = false;
    for (const auto &cached : cache_) {
        float member_best = dot_similarity(feature, cached.primary.data(), length);
        for (const auto &extra : cached.gallery) {
            member_best = std::max(member_best, dot_similarity(feature, extra.data(), length));
        }
        const float member_threshold = cached.gallery.empty() ? cross_camera_threshold : homologous_threshold;
        if (top_key == 0 || member_best > top_score) {
            second_score = top_score;
            second_key = top_key;
            top_score = member_best;
            top_key = cached.key;
            top_face = cached.face_id;
            top_threshold = member_threshold;
            tied = false;
        } else if (member_best == top_score) {
            tied = true;
            second_score = member_best;
            second_key = cached.key;
        } else if (second_key == 0 || member_best > second_score) {
            second_score = member_best;
            second_key = cached.key;
        }
    }
    if (detail) {
        detail->top_key = top_key;
        detail->top_score = top_key ? top_score : 0.0f;
        detail->second_key = second_key;
        detail->second_score = second_key ? second_score : 0.0f;
    }
    const bool margin_ok = second_key == 0 || (top_score - second_score) >= min_member_margin;
    if (tied || top_face == 0 || top_score <= top_threshold || !margin_ok) {
        return FaceObservation{RecognitionStatus::unrecognized, 0, top_key ? top_score : 0.0f};
    }
    return FaceObservation{RecognitionStatus::matched, top_face, top_score};
}

bool FaceFeatureFiles::erase_member_face(std::uint32_t key)
{
    invalidate_cache();
    const auto *entry = roster_.find(key);
    if (!entry || entry->state != MemberState::removal_pending) {
        return false;
    }
    const bool primary_erased = erase(path(entry->face_id, FaceBank::first)) && erase(path(entry->face_id, FaceBank::second));
    erase_gallery(entry->face_id);
    return primary_erased;
}

} // namespace attendance
