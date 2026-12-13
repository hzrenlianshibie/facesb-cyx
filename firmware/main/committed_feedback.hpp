#pragma once

#include "member_roster.hpp"

namespace attendance {

class CheckInOutputs {
public:
    virtual ~CheckInOutputs() = default;
    virtual void pulse_green() = 0;
    virtual void say(std::string_view phrase) = 0;
};

class CommittedFeedback final : public CheckInFeedback {
public:
    CommittedFeedback(const MemberRoster &roster, CheckInFeedback &status, CheckInOutputs &outputs)
        : roster_(roster), status_(status), outputs_(outputs) {}

    void notify(const CheckInNotice &notice) override;

private:
    const MemberRoster &roster_;
    CheckInFeedback &status_;
    CheckInOutputs &outputs_;
};

} // namespace attendance
