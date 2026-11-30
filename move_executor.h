#pragma once
#include "move_protocol.h"
#include "mouse_mixer.h"
#include <algorithm>

// Single synthetic output owner. Driven only by the UDP thread and writer events.
class MoveExecutor {
    move_protocol::Request request_{};
    move_protocol::Ack ack_{};
    uint64_t due_ = 0, deadline_ = 0, activity_ = 0, retry_at_ = 0;
    uint64_t started_ = 0, step_interval_ = 0;
    int steps_ = 0, step_ = 0;
    bool pending_ = false, continued_ = false, cancelled_ = false;
    void stage(move_protocol::Stage value, uint64_t now) {
        ack_.stage = value;
        ack_.written_ns = now;
    }
    void finish(uint64_t now) {
        ack_.status = cancelled_ ? move_protocol::Status::Cancelled : move_protocol::Status::Completed;
        stage(move_protocol::Stage::Done, now);
    }
    void settle(uint64_t now) {
        if (request_.stays_at_target()) {
            finish(now);
            return;
        }
        stage(move_protocol::Stage::Settle, now);
        due_ = now + uint64_t(request_.settle_us) * 1000;
    }
    uint64_t step_due() const {
        if (request_.step_fraction)
            return due_;
        // Send the first step immediately. Space the remainder across the movement interval.
        return started_ + uint64_t(request_.duration_us) * 1000 * step_ / std::max(1, steps_ - 1);
    }
    void advance_out(uint64_t now) {
        if (!step_ && steps_ > 1)
            started_ = now;
        if (++step_ >= steps_) {
            if (!cancelled_)
                settle(now);
        } else if (request_.step_fraction) {
            due_ = now + step_interval_;
        }
    }

  public:
    bool active() const {
        return ack_.status == move_protocol::Status::Active || ack_.status == move_protocol::Status::Accepted;
    }
    uint64_t next_deadline(uint64_t now) const {
        using move_protocol::Stage;
        if (!active())
            return UINT64_MAX;
        if (pending_)
            return deadline_;
        if (retry_at_)
            return std::min(deadline_, retry_at_);
        if (cancelled_ && ack_.stage != Stage::Return)
            return now;
        switch (ack_.stage) {
        case Stage::Out:
            return std::min(deadline_, step_due());
        case Stage::Waiting:
            return std::min(deadline_, continued_ ? now : due_);
        case Stage::Settle:
        case Stage::Hold:
        case Stage::Delay:
            return std::min(deadline_, due_);
        default:
            return now;
        }
    }
    void writer_progress() { retry_at_ = 0; }

    const move_protocol::Ack& ack() const {
        return ack_;
    }
    void start(const move_protocol::Request& r, const EndpointSnapshot& e, uint64_t now, int steps = 1) {
        request_ = r;
        ack_ = {};
        ack_.status = move_protocol::Status::Active;
        ack_.stage = move_protocol::Stage::Out;
        ack_.session = r.session;
        ack_.command = r.command;
        ack_.epoch = r.epoch;
        ack_.generation = r.generation;
        ack_.written_ns = now;
        pending_ = continued_ = cancelled_ = false;
        deadline_ = now + uint64_t(r.budget_us) * 1000;
        due_ = now;
        retry_at_ = 0;
        started_ = now;
        step_interval_ = r.step_fraction ? r.step_interval_ns(e.poll_us) : 0;
        step_ = 0;
        steps_ = steps;
        activity_ = e.activity;
    }
    void stop(move_protocol::Status reason, uint64_t now) {
        if (!active())
            return;
        if (pending_)
            ack_.flags |= 1;
        ack_.status = reason;
        stage(move_protocol::Stage::Done, now);
        pending_ = false;
    }
    void proceed() {
        if (active() && ack_.stage == move_protocol::Stage::Waiting)
            continued_ = true;
    }
    void cancel() {
        if (active() && !cancelled_) {
            cancelled_ = true;
            retry_at_ = 0;
        }
    }
    void event(const WriterEvent& e) {
        using namespace move_protocol;
        if (!active() || e.session != request_.session || e.command != request_.command ||
            e.generation != request_.generation)
            return;
        if (!e.success) {
            stop(Status::WriterFailed, e.written_ns);
            return;
        }
        if (e.kind == REPORT_TRANSACTION_OUT) {
            ack_.out_x += e.dx;
            ack_.out_y += e.dy;
        } else if (e.kind == REPORT_TRANSACTION_RETURN) {
            ack_.return_x += e.dx;
            ack_.return_y += e.dy;
        } else if (e.kind != REPORT_TRANSACTION_PRESS && e.kind != REPORT_TRANSACTION_RELEASE)
            return;
        ack_.residual_x = ack_.out_x + ack_.return_x;
        ack_.residual_y = ack_.out_y + ack_.return_y;
        ack_.written_ns = e.written_ns;
        if (!e.finished)
            return;
        pending_ = false;
        if (e.kind == REPORT_TRANSACTION_OUT) {
            advance_out(e.written_ns);
        } else if (e.kind == REPORT_TRANSACTION_PRESS) {
            if (e.blocked) {
                stop(Status::ButtonActive, e.written_ns);
                return;
            }
            ack_.flags |= 2;
            stage(Stage::Hold, e.written_ns);
            due_ = e.written_ns + uint64_t(request_.press_us) * 1000;
        } else if (e.kind == REPORT_TRANSACTION_RELEASE) {
            ack_.flags |= 4;
            stage(Stage::Delay, e.written_ns);
            due_ = e.written_ns + uint64_t(request_.return_us) * 1000;
        } else {
            finish(e.written_ns);
        }
    }
    // True requests the server's existing final-release/reset obligation.
    bool tick(const EndpointSnapshot& e, uint64_t now) {
        using namespace move_protocol;
        if (!active())
            return false;
        if (!e.ready || e.generation != request_.generation) {
            stop(Status::EndpointChanged, now);
            return true;
        }
        if (e.activity != activity_) {
            stop(Status::Interrupted, now);
            return true;
        }
        if (now >= deadline_) {
            stop(Status::Timeout, now);
            return true;
        }
        if (pending_ || now < retry_at_)
            return false;
        retry_at_ = 0;
        if (cancelled_ && ack_.stage != Stage::Return) {
            if (request_.stays_at_target()) {
                finish(now);
                return false;
            }
            if ((ack_.flags & 2) && !(ack_.flags & 4))
                stage(Stage::Release, now);
            else {
                stage(Stage::Delay, now);
                due_ = now;
            }
        }
        MouseCommand command;
        ReportKind kind = REPORT_NONE;
        uint8_t scheduled = 0;
        switch (ack_.stage) {
        case Stage::Out:
            if (!request_.dx && !request_.dy) {
                settle(now);
                return false;
            }
            if (now < step_due())
                return false;
            if (request_.step_fraction) {
                command.x = request_.step_position(request_.dx, step_ + 1) - ack_.out_x;
                command.y = request_.step_position(request_.dy, step_ + 1) - ack_.out_y;
                if (!command.x && !command.y) {
                    advance_out(now);
                    return false;
                }
            } else {
                command.x = request_.dx * (step_ + 1) / steps_ - ack_.out_x;
                command.y = request_.dy * (step_ + 1) / steps_ - ack_.out_y;
            }
            kind = REPORT_TRANSACTION_OUT;
            break;
        case Stage::Settle:
            if (now < due_)
                return false;
            if (request_.flags & midpoint) {
                stage(Stage::Waiting, now);
                due_ = now + uint64_t(request_.wait_us) * 1000;
                return false;
            }
            stage(request_.button ? Stage::Press : Stage::Delay, now);
            due_ = now + uint64_t(request_.return_us) * 1000;
            return false;
        case Stage::Waiting:
            if (!continued_ && now < due_)
                return false;
            if (!continued_)
                cancelled_ = true;
            stage(!cancelled_ && request_.button ? Stage::Press : Stage::Delay, now);
            due_ = now;
            return false;
        case Stage::Press:
            kind = REPORT_TRANSACTION_PRESS;
            scheduled = uint8_t(1u << (request_.button - 1));
            break;
        case Stage::Hold:
            if (now < due_)
                return false;
            stage(Stage::Release, now);
            return false;
        case Stage::Release:
            kind = REPORT_TRANSACTION_RELEASE;
            break;
        case Stage::Delay:
            if (now < due_)
                return false;
            if (!ack_.residual_x && !ack_.residual_y) {
                finish(now);
                return false;
            }
            stage(Stage::Return, now);
            return false;
        case Stage::Return:
            command.x = -ack_.residual_x;
            command.y = -ack_.residual_y;
            kind = REPORT_TRANSACTION_RETURN;
            break;
        default:
            return false;
        }
        const auto result =
            enqueue_report(command, 0, scheduled, kind, false, request_.session, request_.command, 0,
                           request_.button, activity_, request_.generation);
        if (result == EnqueueResult::Ok)
            pending_ = true;
        else if (result == EnqueueResult::QueueFull)
            retry_at_ = now + uint64_t(e.poll_us) * 1000;
        else {
            stop(Status::EndpointChanged, now);
            return true;
        }
        return false;
    }
};
