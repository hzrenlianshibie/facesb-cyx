#include "member_roster.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace attendance {
namespace {

constexpr std::uint8_t version = 1;
constexpr std::size_t header_size = 2;
constexpr std::size_t entry_header_size = 12;

bool valid_member(const RosterMember &entry)
{
    if (!entry.key || !entry.face_id || entry.user_id.empty() || entry.spoken_name.empty()
        || entry.user_id.size() > MemberRoster::max_text_bytes || entry.spoken_name.size() > MemberRoster::max_text_bytes) {
        return false;
    }
    const bool valid_id = std::all_of(entry.user_id.begin(), entry.user_id.end(), [](unsigned char ch) {
        return ch > ' ' && ch != 0x7f;
    });
    const bool valid_name = std::all_of(entry.spoken_name.begin(), entry.spoken_name.end(), [](unsigned char ch) {
        return ch >= ' ' && ch != 0x7f;
    });
    const bool valid_bank = entry.bank == FaceBank::none || entry.bank == FaceBank::first || entry.bank == FaceBank::second;
    const bool valid_state = entry.state == MemberState::active || entry.state == MemberState::removal_pending
        || (entry.state == MemberState::removed && entry.bank == FaceBank::none);
    return valid_id && valid_name && valid_bank && valid_state;
}

bool can_add(const std::vector<RosterMember> &entries, const RosterMember &entry)
{
    return valid_member(entry) && std::none_of(entries.begin(), entries.end(), [&](const RosterMember &other) {
        return other.key == entry.key || other.face_id == entry.face_id || other.user_id == entry.user_id;
    });
}

void put_u32(std::vector<std::uint8_t> &bytes, std::uint32_t value)
{
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

std::uint32_t get_u32(const std::uint8_t *bytes)
{
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8)
        | (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

bool decode(const std::vector<std::uint8_t> &bytes, std::vector<RosterMember> &entries)
{
    if (bytes.empty()) {
        return true;
    }
    if (bytes.size() < header_size || bytes.size() > MemberRoster::max_encoded_bytes
        || bytes[0] != version || bytes[1] > MemberRoster::max_members) {
        return false;
    }
    std::size_t position = header_size;
    for (unsigned i = 0; i < bytes[1]; ++i) {
        if (bytes.size() - position < entry_header_size) {
            return false;
        }
        const auto *header = bytes.data() + position;
        const std::size_t id_size = header[10];
        const std::size_t name_size = header[11];
        position += entry_header_size;
        if (bytes.size() - position < id_size + name_size) {
            return false;
        }
        const auto *text = reinterpret_cast<const char *>(bytes.data() + position);
        constexpr MemberState states[]{MemberState::active, MemberState::removal_pending, MemberState::removed};
        if (header[8] >= std::size(states)) {
            return false;
        }
        RosterMember entry{get_u32(header), get_u32(header + 4), std::string(text, id_size),
                           std::string(text + id_size, name_size), states[header[8]], static_cast<FaceBank>(header[9])};
        if (!can_add(entries, entry)) {
            return false;
        }
        entries.push_back(std::move(entry));
        position += id_size + name_size;
    }
    return position == bytes.size();
}

} // namespace

bool MemberRoster::open()
{
    std::vector<std::uint8_t> bytes;
    std::vector<RosterMember> entries;
    healthy_ = storage_.read(bytes) && decode(bytes, entries);
    entries_ = healthy_ ? std::move(entries) : std::vector<RosterMember>{};
    return healthy_;
}

bool MemberRoster::publish(std::vector<RosterMember> entries)
{
    std::vector<std::uint8_t> bytes{version, static_cast<std::uint8_t>(entries.size())};
    for (const auto &entry : entries) {
        put_u32(bytes, entry.key);
        put_u32(bytes, entry.face_id);
        bytes.push_back(entry.state == MemberState::active ? 0 : entry.state == MemberState::removal_pending ? 1 : 2);
        bytes.push_back(static_cast<std::uint8_t>(entry.bank));
        bytes.push_back(static_cast<std::uint8_t>(entry.user_id.size()));
        bytes.push_back(static_cast<std::uint8_t>(entry.spoken_name.size()));
        bytes.insert(bytes.end(), entry.user_id.begin(), entry.user_id.end());
        bytes.insert(bytes.end(), entry.spoken_name.begin(), entry.spoken_name.end());
    }
    if (!storage_.write(bytes)) {
        // A failed commit may have reached flash. Reload before making any more decisions.
        healthy_ = false;
        return false;
    }
    entries_ = std::move(entries);
    return true;
}

bool MemberRoster::add_identity(RosterMember entry)
{
    if (!healthy_ || entries_.size() == max_members || entry.state != MemberState::active
        || entry.bank != FaceBank::none || !can_add(entries_, entry)) {
        return false;
    }
    auto updated = entries_;
    updated.push_back(std::move(entry));
    return publish(std::move(updated));
}

const RosterMember *MemberRoster::find(std::uint32_t key) const
{
    if (!healthy_) {
        return nullptr;
    }
    const auto match = std::find_if(entries_.begin(), entries_.end(), [key](const auto &entry) { return entry.key == key; });
    return match == entries_.end() ? nullptr : &*match;
}

const RosterMember *MemberRoster::find_by_user_id(std::string_view user_id) const
{
    if (!healthy_ || user_id.empty()) {
        return nullptr;
    }
    const auto match = std::find_if(entries_.begin(), entries_.end(),
                                    [user_id](const auto &entry) { return entry.user_id == user_id; });
    return match == entries_.end() ? nullptr : &*match;
}

std::string_view MemberRoster::upload_id(std::uint32_t key) const
{
    const auto *entry = find(key);
    return entry ? std::string_view(entry->user_id) : std::string_view{};
}

std::optional<std::uint32_t> MemberRoster::member_key(std::uint32_t face_id) const
{
    if (healthy_) {
        for (const auto &entry : entries_) {
            if (entry.face_id == face_id && entry.bank != FaceBank::none) {
                return entry.key;
            }
        }
    }
    return std::nullopt;
}

MemberState MemberRoster::member_state(std::uint32_t key)
{
    const auto *entry = find(key);
    return entry ? entry->state : healthy_ ? MemberState::unknown : MemberState::storage_error;
}

bool MemberRoster::activate_face(std::uint32_t key, FaceBank bank)
{
    const auto *entry = find(key);
    if (!entry || entry->state == MemberState::removal_pending || entry->bank == bank
        || (bank != FaceBank::first && bank != FaceBank::second)) {
        return false;
    }
    auto updated = entries_;
    auto &target = updated[entry - entries_.data()];
    target.bank = bank;
    target.state = MemberState::active;
    return publish(std::move(updated));
}

bool MemberRoster::save_removal_state(std::uint32_t key, MemberState next)
{
    const auto *entry = find(key);
    if (!entry || !((entry->state == MemberState::active && next == MemberState::removal_pending)
                    || (entry->state == MemberState::removal_pending && next == MemberState::removed))) {
        return false;
    }
    auto updated = entries_;
    auto &target = updated[entry - entries_.data()];
    target.state = next;
    if (next == MemberState::removed) {
        target.bank = FaceBank::none;
    }
    return publish(std::move(updated));
}

bool MemberRoster::sync_from_server(const std::vector<RosterSyncItem> &remote_members)
{
    if (!healthy_) {
        return false;
    }
    auto updated = entries_;
    bool changed = false;

    auto next_free_key = [&]() -> std::uint32_t {
        std::uint32_t candidate = 100;
        while (std::any_of(updated.begin(), updated.end(), [candidate](const auto &m) { return m.key == candidate; })) {
            ++candidate;
        }
        return candidate;
    };
    auto next_free_face_id = [&]() -> std::uint32_t {
        std::uint32_t candidate = 600;
        while (std::any_of(updated.begin(), updated.end(), [candidate](const auto &m) { return m.face_id == candidate; })) {
            ++candidate;
        }
        return candidate;
    };

    for (const auto &item : remote_members) {
        if (item.user_id.empty() || item.spoken_name.empty()) {
            continue;
        }
        const auto trimmed_name = item.spoken_name.substr(0, max_text_bytes);
        auto it = std::find_if(updated.begin(), updated.end(),
                               [&](const auto &m) { return m.user_id == item.user_id; });
        if (it != updated.end()) {
            if (it->spoken_name != trimmed_name) {
                RosterMember probe = *it;
                probe.spoken_name = trimmed_name;
                if (valid_member(probe)) {
                    it->spoken_name = trimmed_name;
                    changed = true;
                }
            }
            if (it->state == MemberState::removed) {
                it->state = MemberState::active;
                it->bank = FaceBank::none;
                changed = true;
            }
        } else if (updated.size() < max_members) {
            RosterMember added{next_free_key(), next_free_face_id(), item.user_id, trimmed_name,
                               MemberState::active, FaceBank::none};
            if (can_add(updated, added)) {
                updated.push_back(std::move(added));
                changed = true;
            }
        }
    }
    return !changed || publish(std::move(updated));
}

} // namespace attendance
