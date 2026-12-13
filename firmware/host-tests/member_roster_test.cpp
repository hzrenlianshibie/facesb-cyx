#include "file_checkin_feedback.hpp"
#include "committed_feedback.hpp"
#include "face_feature_files.hpp"
#include "member_roster.hpp"

#include <iostream>
#include <iterator>

namespace {
using namespace attendance;
using namespace attendance_test;

class FileRoster final : public MemberRosterStorage {
public:
    explicit FileRoster(const std::filesystem::path &path) : path_(path) {}

    bool read(std::vector<std::uint8_t> &bytes) override
    {
        if (!std::filesystem::exists(path_)) {
            bytes.clear();
            return true;
        }
        bytes.resize(std::filesystem::file_size(path_));
        std::ifstream file(path_, std::ios::binary);
        return static_cast<bool>(file.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
    }

    bool write(const std::vector<std::uint8_t> &bytes) override
    {
        if (fail_before_write) {
            return false;
        }
        std::ofstream file(path_, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        file.close();
        return file.good() && !fail_after_write;
    }

    bool fail_after_write = false;
    bool fail_before_write = false;

private:
    std::filesystem::path path_;
};

class TestFaces final : public MemberFaceStore {
public:
    bool erase_member_face(std::uint32_t key) override
    {
        require(key == 7, "remove the intended member only");
        return available;
    }
    bool available = false;
};

void check_roster(const std::filesystem::path &directory)
{
    const auto registry = directory / "roster.bin";
    const auto image = directory / "events.bin";
    std::filesystem::remove(registry);
    FileRoster store(registry);
    MemberRoster roster(store);
    require(roster.open() && roster.add_identity({7, 501, "DEMO-01", "小林"})
                && roster.add_identity({8, 502, "DEMO-02", "小陈"}), "stage synthetic stable identities");
    require(!roster.add_identity({7, 801, "DEMO-03", "Third"})
                && !roster.add_identity({9, 501, "DEMO-03", "Third"})
                && !roster.add_identity({9, 601, "DEMO-01", "Third"}), "reserve each key, face ID and external identity");
    require(!roster.member_key(501) && roster.activate_face(7, FaceBank::first), "activate a stored face");
    FileFlash flash(image, 1);
    AttendanceQueue queue(flash, 71);
    RecordingCheckInFeedback feedback(image);
    require(process_face_observation(queue, roster, roster, {RecognitionStatus::matched, 501}, 100, feedback)
                == CheckInStatus::recorded, "queue a check-in for the stable key");

    FileRoster reopened_store(registry);
    MemberRoster reopened(reopened_store);
    require(reopened.open() && reopened.member_key(501) == 7 && reopened.find(7)->spoken_name == "小林",
            "reload the face-to-member mapping and spoken name after restart");
    require(reopened.activate_face(7, FaceBank::second) && reopened.find(7)->bank == FaceBank::second,
            "re-enrollment publishes the other feature bank under the same member identity");
    TestFaces faces;
    require(remove_member(7, reopened, faces) == MemberRemoval::retry_required
                && !reopened.activate_face(7, FaceBank::first), "block re-enrollment while deletion is pending");
    require(process_face_observation(queue, reopened, reopened, {RecognitionStatus::matched, 501}, 32100, feedback)
                == CheckInStatus::member_disabled, "a stale match for the pending removal cannot be recorded");
    MemberRoster restarted(reopened_store);
    require(restarted.open() && restarted.member_state(7) == MemberState::removal_pending, "recover durable pending deletion");
    faces.available = true;
    require(remove_member(7, restarted, faces) == MemberRemoval::removed && !restarted.member_key(501)
                && restarted.upload_id(7) == "DEMO-01", "remove matching but keep the historical upload identity");
    std::size_t cursor = 0;
    Event saved{};
    require(queue.next(cursor, saved) == QueueStatus::ok && restarted.upload_id(saved.member_key) == "DEMO-01"
                && queue.next(cursor, saved) == QueueStatus::end, "earlier queued record keeps its original member ID");
    require(restarted.activate_face(7, FaceBank::first) && restarted.member_key(501) == 7,
            "explicit re-enrollment retains the reserved identity");

    reopened_store.fail_after_write = true;
    require(!restarted.activate_face(7, FaceBank::second) && !restarted.healthy() && !restarted.member_key(501),
            "ambiguous commit disables further lookups until reload");
    reopened_store.fail_after_write = false;
    require(restarted.open() && restarted.find(7)->bank == FaceBank::second, "reload the actual commit result");
    require(reopened_store.write({1, 1, 7}) && !restarted.open() && restarted.member_state(7) == MemberState::storage_error,
            "truncated snapshots fail closed");
    std::cout << "PASS durable roster, distinct identities, bank replacement, deletion history, and ambiguous commit recovery\n";
}

void check_feature_files(const std::filesystem::path &directory)
{
    const auto registry = directory / "features-roster.bin";
    const std::string prefix = (directory / "trial-").string();
    std::filesystem::remove(registry);
    FileRoster store(registry);
    MemberRoster roster(store);
    require(roster.open() && roster.add_identity({7, 501, "DEMO-01", "First"})
                && roster.add_identity({8, 502, "DEMO-02", "Second"}), "create isolated member fixtures");
    FaceFeatureFiles faces(roster, prefix);
    const float first[]{1.0f, 0.0f, 0.0f};
    const float second[]{0.0f, 1.0f, 0.0f};
    const float updated[]{0.0f, 0.0f, 1.0f};
    const auto matched_face = [&](const auto &feature, std::uint32_t expected) {
        const auto result = faces.recognize(feature, std::size(feature));
        return result && result->status == RecognitionStatus::matched && result->face_id == expected;
    };
    require(faces.enroll(7, first, std::size(first)) && faces.enroll(8, second, std::size(second))
                && matched_face(first, 501) && matched_face(second, 502),
            "recognize exact persistent profile IDs from real feature-file code");
    require(faces.enroll(7, updated, std::size(updated)) && matched_face(updated, 501),
            "replace the active vector while keeping its identity");
    const auto previous = faces.recognize(first, std::size(first));
    require(previous && previous->status == RecognitionStatus::unrecognized, "discard the previous bank for matching");
    require(remove_member(7, roster, faces) == MemberRemoval::removed && !std::filesystem::exists(prefix + "501-a")
                && !std::filesystem::exists(prefix + "501-b"), "remove both versions of the selected feature only");
    require(matched_face(second, 502) && roster.upload_id(8) == "DEMO-02",
            "deleting the preceding member cannot shift the other face to another member");
    require(remove_member(7, roster, faces) == MemberRemoval::removed, "repeat a completed removal idempotently");
    std::ofstream corrupt(prefix + "502-a", std::ios::binary | std::ios::trunc);
    corrupt << "Bad feature";
    corrupt.close();
    // Steady-state recognition uses the in-memory cache without re-reading Flash on every frame.
    require(matched_face(second, 502) && faces.cached_count() == 1, "steady-state recognition uses in-memory feature cache");
    faces.invalidate_cache();
    require(!faces.recognize(second, std::size(second)), "an unreadable feature fails the observation closed on load");

    // Multi-template Gallery + homologous auto-upgrade + threshold tightening (0.45 -> 0.50) + margin + box checks.
    const auto g_registry = directory / "gallery-roster.bin";
    const std::string g_prefix = (directory / "gallery-").string();
    std::filesystem::remove(g_registry);
    FileRoster g_store(g_registry);
    MemberRoster g_roster(g_store);
    require(g_roster.open() && g_roster.add_identity({9, 503, "DEMO-03", "Gallery"}), "create gallery fixture");
    FaceFeatureFiles gallery_faces(g_roster, g_prefix);
    const float phone_photo[]{1.0f, 0.0f, 0.0f};
    const float live_angle_1[]{0.62f, 0.7846018f, 0.0f}; // cos with phone = 0.62 -> passes live_upgrade_min_score (0.60)
    const float loose_stranger[]{0.47f, 0.0f, 0.8826664f}; // cos with phone = 0.47 (passes 0.45 before upgrade, rejected by 0.50 after!)
    const float live_angle_2[]{0.0f, 0.0f, 1.0f};
    require(gallery_faces.enroll(9, phone_photo, std::size(phone_photo)), "enroll phone baseline");
    const auto pre_upgrade_loose = gallery_faces.recognize(loose_stranger, std::size(loose_stranger));
    require(pre_upgrade_loose && pre_upgrade_loose->status == RecognitionStatus::matched && pre_upgrade_loose->face_id == 503,
            "before live homologous upgrade, cross-camera threshold 0.45 admits 0.47 match");
    require(!gallery_faces.learn_live_sample(9, live_angle_1, std::size(live_angle_1), 0.55f),
            "borderline 0.55 score must not write to live gallery");
    require(gallery_faces.learn_live_sample(9, live_angle_1, std::size(live_angle_1), 0.62f)
                && gallery_faces.template_count(9) == 2 && std::filesystem::exists(g_prefix + "503-g1"),
            "learn_live_sample saves high-confidence live OV2640 template to -g1");
    const auto post_upgrade_loose = gallery_faces.recognize(loose_stranger, std::size(loose_stranger));
    require(post_upgrade_loose && post_upgrade_loose->status == RecognitionStatus::unrecognized,
            "after live homologous upgrade, threshold tightens to 0.50 and rejects loose 0.47 phone-only match");
    const auto matched_g1 = gallery_faces.recognize(live_angle_1, std::size(live_angle_1));
    require(matched_g1 && matched_g1->status == RecognitionStatus::matched && matched_g1->score > 0.99f,
            "gallery recognizes live angle template at full homologous similarity");
    require(gallery_faces.learn_live_sample(9, live_angle_2, std::size(live_angle_2), 0.65f)
                && gallery_faces.template_count(9) == 3 && std::filesystem::exists(g_prefix + "503-g2"),
            "second distinct live angle populates -g2 (3 total templates)");
    const float angle_3[]{0.0f, 0.8f, 0.6f};
    const float angle_4[]{0.8f, 0.0f, 0.6f};
    for (int slot = 3; slot <= 9; ++slot) {
        const float *vec = (slot % 2 == 1) ? angle_3 : angle_4;
        require(gallery_faces.add_gallery_angle(9, vec, 3), "append extra angle up to 10 total templates");
    }
    require(gallery_faces.template_count(9) == 10 && std::filesystem::exists(g_prefix + "503-g9"),
            "add_gallery_angle expands member templates up to 10 angles (-g1..-g9)");
    require(gallery_faces.clear_all_galleries() >= 1
                && !std::filesystem::exists(g_prefix + "503-g1") && !std::filesystem::exists(g_prefix + "503-g9"),
            "clear_all_galleries cleans up all gallery files cleanly");
    // Second member margin guard: close scores (< 0.06 margin) between two enrolled members are rejected.
    require(g_roster.add_identity({10, 504, "DEMO-04", "Peer"}), "create second gallery fixture");
    const float close_a[]{0.75f, 0.6614378f, 0.0f};
    const float close_b[]{0.69f, 0.7238094f, 0.0f};
    require(gallery_faces.enroll(9, close_a, std::size(close_a)) && gallery_faces.enroll(10, close_b, std::size(close_b)),
            "re-enroll close pair to test margin guard");
    const float midpoint[]{0.72f, 0.6939741f, 0.0f};
    const auto margin_reject = gallery_faces.recognize(midpoint, std::size(midpoint));
    require(margin_reject && margin_reject->status == RecognitionStatus::unrecognized,
            "margin guard rejects ambiguous match when top-2 scores are within 0.06");
    require(remove_member(9, g_roster, gallery_faces) == MemberRemoval::removed
                && remove_member(10, g_roster, gallery_faces) == MemberRemoval::removed,
            "removing members cleans up all remaining files");
    require(usable_live_face_box(50, 40, 120, 110, 320, 240)
                && usable_live_face_box(2, 30, 80, 110, 320, 240) // near-edge close-up is accepted cleanly
                && !usable_live_face_box(10, 10, 40, 40, 320, 240) // too small (30x30 < 36)
                && !usable_live_face_box(-1, 30, 80, 110, 320, 240) // out of left frame bound
                && !usable_live_face_box(260, 30, 325, 110, 320, 240), // out of right frame bound
            "live face bounding box guard filters tiny and out-of-bounds detections");
    std::cout << "PASS real feature-file lookup, isolated deletion, re-enrollment, and corruption rejection\n";
}

void check_interrupted_enrollment(const std::filesystem::path &directory)
{
    const auto registry = directory / "interrupted-roster.bin";
    const std::string prefix = (directory / "interrupted-").string();
    std::filesystem::remove(registry);
    FileRoster storage(registry);
    MemberRoster roster(storage);
    FaceFeatureFiles features(roster, prefix);
    const float original[]{1.0f, 0.0f};
    const float replacement[]{0.0f, 1.0f};
    require(roster.open() && roster.add_identity({7, 501, "DEMO-01", "First"}), "stage first-time enrollment");
    storage.fail_before_write = true;
    require(!features.enroll(7, original, std::size(original)) && !roster.healthy(),
            "a feature written before an interrupted first roster commit is not enrolled");
    storage.fail_before_write = false;
    require(roster.open() && !roster.member_key(501), "restart ignores the uncommitted first feature file");
    auto found = features.recognize(original, std::size(original));
    require(found && found->status == RecognitionStatus::unrecognized, "an uncommitted face cannot be matched");
    require(features.enroll(7, original, std::size(original)), "retry enrollment after restart");

    std::ofstream interrupted(prefix + "501-b", std::ios::binary | std::ios::trunc);
    interrupted << "partial replacement feature";
    interrupted.close();
    require(roster.open(), "restart after interrupting the inactive feature write");
    found = features.recognize(original, std::size(original));
    require(found && found->face_id == 501, "a partial inactive file cannot damage the published feature");

    storage.fail_before_write = true;
    require(!features.enroll(7, replacement, std::size(replacement)), "interrupt before replacement publication");
    storage.fail_before_write = false;
    require(roster.open() && roster.find(7)->bank == FaceBank::first, "restart retains the old published bank");
    found = features.recognize(original, std::size(original));
    require(found && found->face_id == 501, "old face survives a complete but uncommitted replacement");
    storage.fail_after_write = true;
    require(!features.enroll(7, replacement, std::size(replacement)), "interrupt after replacement commit reaches storage");
    storage.fail_after_write = false;
    require(roster.open() && roster.find(7)->bank == FaceBank::second && roster.upload_id(7) == "DEMO-01",
            "restart discovers the committed replacement and preserves its upload identity");
    found = features.recognize(replacement, std::size(replacement));
    require(found && found->face_id == 501, "match the replacement after a completed publication");
    std::cout << "PASS first enrollment and replacement interruption before feature completion, before commit, and after commit\n";
}

class RecordingOutputs final : public CheckInOutputs {
public:
    void pulse_green() override { ++pulses; }
    void say(std::string_view phrase) override { phrases.emplace_back(phrase); }

    unsigned pulses = 0;
    std::vector<std::string> phrases;
};

void check_feedback(const std::filesystem::path &directory)
{
    const auto registry = directory / "feedback-roster.bin";
    const auto image = directory / "feedback-events.bin";
    std::filesystem::remove(registry);
    FileRoster store(registry);
    MemberRoster roster(store);
    require(roster.open() && roster.add_identity({7, 501, "DEMO-01", "小林"})
                && roster.activate_face(7, FaceBank::first), "register a named member");
    FileFlash flash(image, 1);
    AttendanceQueue queue(flash, 72);
    RecordingCheckInFeedback stored_notice(image);
    RecordingOutputs outputs;
    CommittedFeedback feedback(roster, stored_notice, outputs);

    require(process_face_observation(queue, roster, roster, {RecognitionStatus::matched, 777}, 100, feedback)
                == CheckInStatus::invalid_input, "unknown face mapping");
    flash.interrupt_program(0, 8);
    require(process_face_observation(queue, roster, roster, {RecognitionStatus::matched, 501}, 200, feedback)
                == CheckInStatus::storage_error && outputs.pulses == 0 && outputs.phrases.empty(),
            "failed storage and absent mapping make no sound and light");
    require(process_face_observation(queue, roster, roster, {RecognitionStatus::matched, 501}, 300, feedback)
                == CheckInStatus::recorded && outputs.pulses == 1 && outputs.phrases == std::vector<std::string>{"小林打卡成功"},
            "commit produces the correct name and one light pulse");
    require(process_face_observation(queue, roster, roster, {RecognitionStatus::matched, 501}, 500, feedback)
                == CheckInStatus::repeated, "same person repeat");
    require(roster.save_removal_state(7, MemberState::removal_pending)
                && process_face_observation(queue, roster, roster, {RecognitionStatus::matched, 501}, 31000, feedback)
                    == CheckInStatus::member_disabled
                && outputs.pulses == 1 && outputs.phrases.size() == 1,
            "repeated and disabled events never produce a success output");
    std::cout << "PASS named speech and light are dispatched only for a confirmed stored check-in\n";
}
}

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "supply a directory for the simulated roster");
        const std::filesystem::path directory(argv[1]);
        std::filesystem::create_directories(directory);
        check_roster(directory);
        check_feature_files(directory);
        check_interrupted_enrollment(directory);
        check_feedback(directory);
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
