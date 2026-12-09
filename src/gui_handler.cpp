#include "gui_handler.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <thread>

// Static member initialization
int GUIHandler::confidence_trackbar_value_ = 50;
int GUIHandler::correlation_trackbar_value_ = 10;  // ADD THIS LINE

GUIHandler::GUIHandler(std::shared_ptr<AppState> state, StepperController* stepper)
    : state_(state),
      stepper_(stepper),
      window_name_("Camera Classifier"),
      panel_width_(1280),
      panel_height_(430),
      stats_height_(30),
      frame_display_width_(640),
      frame_display_height_(480),
      actual_display_height_(480) {
}

GUIHandler::~GUIHandler() {
    cleanup();
}

void GUIHandler::onConfidenceChange(int value, void* userdata) {
    GUIHandler* gui = static_cast<GUIHandler*>(userdata);
    gui->state_->confidence_threshold = value / 100.0f;
}

void GUIHandler::initialize() {
    cv::namedWindow(window_name_, cv::WINDOW_AUTOSIZE);
    cv::setMouseCallback(window_name_, mouseCallback, this);

    confidence_trackbar_value_ = static_cast<int>(state_->confidence_threshold * 100);
    cv::createTrackbar("Confidence %", window_name_,
                      &confidence_trackbar_value_, 100,
                      onConfidenceChange, this);

    cv::createTrackbar("Trigger Threshold %", window_name_,
                      &correlation_trackbar_value_, 100, nullptr);

    createControlPanel();
    std::cout << "GUI initialized" << std::endl;
}

void GUIHandler::createControlPanel() {
    control_panel_ = cv::Mat(panel_height_, panel_width_, CV_8UC3, cv::Scalar(50, 50, 50));
}

void GUIHandler::drawButton(cv::Mat& img, const cv::Rect& rect,
                           const std::string& text, const cv::Scalar& color) {
    // Draw button background
    cv::rectangle(img, rect, color, -1);
    cv::rectangle(img, rect, cv::Scalar(100, 100, 100), 2);

    // Draw button text
    int baseline = 0;
    cv::Size text_size = cv::getTextSize(text, cv::FONT_HERSHEY_SIMPLEX,
                                         0.35, 1, &baseline);
    cv::Point text_origin(
        rect.x + (rect.width - text_size.width) / 2,
        rect.y + (rect.height + text_size.height) / 2
    );
    cv::putText(img, text, text_origin, cv::FONT_HERSHEY_SIMPLEX,
                0.35, cv::Scalar(0, 0, 0), 1);
}

void GUIHandler::updateControlPanel() {
    control_panel_ = cv::Mat(panel_height_, panel_width_, CV_8UC3, cv::Scalar(50, 50, 50));

    state_->correlation_threshold = correlation_trackbar_value_;

    // --- Buttons row (left-aligned, small) ---
    const int btn_w = 130, btn_h = 30, btn_y = 20, btn_gap = 8, btn_x0 = 10;


    std::string auto_text = state_->trigger_enabled ? "AUTO: ON" : "AUTO: OFF";
    cv::Scalar auto_color = state_->trigger_enabled ? cv::Scalar(0, 200, 0) : cv::Scalar(0, 0, 180);
    std::string pause_text = state_->paused ? "RESUME" : "PAUSE";
    cv::Scalar pause_color = state_->paused ? cv::Scalar(100, 200, 100) : cv::Scalar(100, 100, 200);
    drawButton(control_panel_, cv::Rect(btn_x0,                       btn_y, btn_w, btn_h), pause_text,    pause_color);
    drawButton(control_panel_, cv::Rect(btn_x0 +   btn_w + btn_gap,   btn_y, btn_w, btn_h), "CAPTURE",     cv::Scalar(150, 150, 255));
    drawButton(control_panel_, cv::Rect(btn_x0 + 2*(btn_w + btn_gap), btn_y, btn_w, btn_h), "CLEAR QUEUE", cv::Scalar(200, 200, 100));
    drawButton(control_panel_, cv::Rect(btn_x0 + 3*(btn_w + btn_gap), btn_y, btn_w, btn_h), "EXIT",        cv::Scalar(80, 80, 180));
    drawButton(control_panel_, cv::Rect(btn_x0 + 4*(btn_w + btn_gap), btn_y, btn_w, btn_h), auto_text, auto_color);

    // --- Info row ---
    const int info_y = btn_y + btn_h + 25;
    const int col2_x = panel_width_ / 2;
    const cv::Scalar text_color(220, 220, 220);

    std::string status;
    {
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        status = state_->status_message;
    }
    cv::putText(control_panel_, "STATUS: " + status,
                cv::Point(20, info_y), cv::FONT_HERSHEY_SIMPLEX, 0.5, text_color, 1);

    double correlation = state_->correlation_value.load();
    int correlation_percent = static_cast<int>(correlation * 100);
    int threshold = state_->correlation_threshold.load();
    cv::putText(control_panel_,
                "Correlation: " + std::to_string(correlation_percent) + "% (Threshold: " + std::to_string(threshold) + "%)",
                cv::Point(20, info_y + 30), cv::FONT_HERSHEY_SIMPLEX, 0.5, text_color, 1);

    std::string result;
    float confidence;
    {
        std::lock_guard<std::mutex> lock(state_->result_mutex);
        result = state_->classification_result;
        confidence = state_->classification_confidence;
    }
    cv::putText(control_panel_, "CLASSIFICATION:", cv::Point(col2_x, info_y),
                cv::FONT_HERSHEY_SIMPLEX, 0.5, text_color, 1);
    if (!result.empty()) {
        cv::putText(control_panel_, result, cv::Point(col2_x, info_y + 30),
                   cv::FONT_HERSHEY_SIMPLEX, 0.7, cv::Scalar(100, 255, 100), 2);
        char conf_buf[32];
        snprintf(conf_buf, sizeof(conf_buf), "Confidence: %.1f%%", confidence * 100);
        cv::putText(control_panel_, conf_buf, cv::Point(col2_x, info_y + 60),
                   cv::FONT_HERSHEY_SIMPLEX, 0.5, text_color, 1);
    }

    drawManualControlPanel();
}

// ── Manual hexapod control panel ────────────────────────────────────────────

namespace {
struct GridCell { int row; int col; };
// Spatial layout mirroring the hexapod viewed from above (row 0=front,
// 2=back; col 0=left, 1=right), per the user-specified grouping: leg 4
// upper-right, 5 upper-left, 2 mid-right, 3 mid-left, 0 lower-right,
// 1 lower-left.
constexpr GridCell kLegGridPos[6] = {
    {2, 1},  // leg 0: lower right
    {2, 0},  // leg 1: lower left
    {1, 1},  // leg 2: mid right
    {1, 0},  // leg 3: mid left
    {0, 1},  // leg 4: upper right
    {0, 0},  // leg 5: upper left
};

// Hip mounting orientation varies by leg, so the same F/B command looks
// like "extend" on one leg and "retract" on another even though F always
// means "swing toward the robot's front" in an absolute sense (hip1/hip5
// pin polarity was already fixed in the .ino so F/B are uniform that way -
// see hexapod-startup-routine-status memory). This table is about the
// *visual* extend/retract label only, confirmed against real hardware by
// the user on 2026-09-03: hip 2 is the only one where Back looks like
// "extend" and Forward looks like "retract" (the naive assumption every
// other hip button originally used) - every other hip is the opposite.
constexpr bool kHipExtendIsBack[6] = {false, false, true, false, false, false};
}  // namespace

cv::Rect GUIHandler::motorsToggleRect() const {
    return cv::Rect(10, kManualToggleRowY, 130, 30);
}

cv::Rect GUIHandler::legHipButtonRect(int leg, int which) const {
    const GridCell& cell = kLegGridPos[leg];
    int block_x = kGridColX[cell.col] + kLegGridXOffset[leg] + kGridLabelW;
    int x = block_x + which * (kGridBtnW + kGridBtnGap);
    return cv::Rect(x, kGridRowY[cell.row], kGridBtnW, kGridBtnH);
}

cv::Rect GUIHandler::legFootButtonRect(int leg, int which) const {
    const GridCell& cell = kLegGridPos[leg];
    int block_x = kGridColX[cell.col] + kLegGridXOffset[leg] + kGridLabelW;
    int x = block_x + which * (kGridBtnW + kGridBtnGap);
    int y = kGridRowY[cell.row] + kGridBtnH + kGridRowGap;
    return cv::Rect(x, y, kGridBtnW, kGridBtnH);
}

cv::Rect GUIHandler::legBlockRect(int leg) const {
    const GridCell& cell = kLegGridPos[leg];
    int left = kGridColX[cell.col] + kLegGridXOffset[leg];
    int top = kGridRowY[cell.row];
    cv::Rect last_hip = legHipButtonRect(leg, 2);
    cv::Rect last_foot = legFootButtonRect(leg, 2);
    int right = last_hip.x + last_hip.width;
    int bottom = last_foot.y + last_foot.height;
    return cv::Rect(left, top, right - left, bottom - top);
}

void GUIHandler::hipExtend(int leg) {
    if (!stepper_) return;
    if (kHipExtendIsBack[leg]) stepper_->moveLegBack(leg);
    else stepper_->moveLegForward(leg);
}

void GUIHandler::hipRetract(int leg) {
    if (!stepper_) return;
    if (kHipExtendIsBack[leg]) stepper_->moveLegForward(leg);
    else stepper_->moveLegBack(leg);
}

cv::Rect GUIHandler::extendAllFeetRect() const {
    return cv::Rect(10, kManualActAllRowY, 150, 28);
}

cv::Rect GUIHandler::retractAllFeetRect() const {
    return cv::Rect(170, kManualActAllRowY, 150, 28);
}

cv::Rect GUIHandler::extendAllHipsRect() const {
    return cv::Rect(330, kManualActAllRowY, 150, 28);
}

cv::Rect GUIHandler::stepForwardRect() const {
    return cv::Rect(10, kManualGaitRowY, 150, 28);
}

cv::Rect GUIHandler::stepForwardPauseRect() const {
    return cv::Rect(170, kManualGaitRowY, 150, 28);
}

cv::Rect GUIHandler::extendThirdRect() const {
    return cv::Rect(10, kManualExtendThirdRowY, 310, 28);
}

cv::Rect GUIHandler::step1Rect() const {
    return cv::Rect(330, kManualTripodFwdRowY, 140, 28);
}

cv::Rect GUIHandler::step2Rect() const {
    return cv::Rect(330, kManualTripodExtRowY, 140, 28);
}

cv::Rect GUIHandler::homeRect() const {
    return cv::Rect(10, kManualHomeRowY, 310, 28);
}

cv::Rect GUIHandler::rightForwardRect() const {
    return cv::Rect(10, kManualTripodFwdRowY, 150, 28);
}

cv::Rect GUIHandler::leftForwardRect() const {
    return cv::Rect(170, kManualTripodFwdRowY, 150, 28);
}

cv::Rect GUIHandler::rightFootMidRect() const {
    return cv::Rect(10, kManualTripodExtRowY, 150, 28);
}

cv::Rect GUIHandler::leftFootMidRect() const {
    return cv::Rect(170, kManualTripodExtRowY, 150, 28);
}

void GUIHandler::drawManualControlPanel() {
    const cv::Scalar text_color(220, 220, 220);

    // Motors ON/OFF toggle
    bool enabled = state_->steppers_enabled;
    drawButton(control_panel_, motorsToggleRect(), enabled ? "MOTORS: ON" : "MOTORS: OFF",
               enabled ? cv::Scalar(0, 200, 0) : cv::Scalar(0, 0, 180));

    // Battery voltage + warning indicator, to the right of the toggle
    float volts = state_->battery_voltage;
    char batt_buf[48];
    if (volts >= 0.0f) snprintf(batt_buf, sizeof(batt_buf), "BATTERY: %.2fV", volts);
    else snprintf(batt_buf, sizeof(batt_buf), "BATTERY: --");
    cv::putText(control_panel_, batt_buf, cv::Point(160, kManualToggleRowY + 20),
                cv::FONT_HERSHEY_SIMPLEX, 0.5, text_color, 1);

    if (state_->battery_warning) {
        cv::putText(control_panel_, "LOW BATTERY", cv::Point(340, kManualToggleRowY + 20),
                    cv::FONT_HERSHEY_SIMPLEX, 0.55, cv::Scalar(0, 0, 255), 2);
    }

    // Per-leg hip (swing) + foot (extend/retract) button grid, arranged in
    // kLegGridPos to spatially mirror the hexapod viewed from above. Hip
    // and foot rows share the same E/M/R nomenclature and left-to-right
    // ordering at the user's request - but unlike feet, which command (F or
    // B) each hip's E/R actually sends is per-leg (see kHipExtendIsBack):
    // hip mounting orientation means the same physical swing direction
    // looks like "extend" on some legs and "retract" on others. See
    // stepper_controller.h for what moveLegForward/moveLegBack actually do.
    for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
        const GridCell& cell = kLegGridPos[leg];
        int block_x = kGridColX[cell.col] + kLegGridXOffset[leg];
        int hip_y = kGridRowY[cell.row];
        int foot_y = hip_y + kGridBtnH + kGridRowGap;

        cv::putText(control_panel_, "H" + std::to_string(leg), cv::Point(block_x, hip_y + kGridBtnH - 6),
                    cv::FONT_HERSHEY_SIMPLEX, 0.32, text_color, 1);
        drawButton(control_panel_, legHipButtonRect(leg, 0), "E", cv::Scalar(150, 150, 255));
        drawButton(control_panel_, legHipButtonRect(leg, 1), "M", cv::Scalar(0, 200, 255));
        drawButton(control_panel_, legHipButtonRect(leg, 2), "R", cv::Scalar(150, 255, 150));

        cv::putText(control_panel_, "F" + std::to_string(leg), cv::Point(block_x, foot_y + kGridBtnH - 6),
                    cv::FONT_HERSHEY_SIMPLEX, 0.32, text_color, 1);
        drawButton(control_panel_, legFootButtonRect(leg, 0), "E", cv::Scalar(150, 255, 150));
        drawButton(control_panel_, legFootButtonRect(leg, 1), "M", cv::Scalar(0, 200, 255));
        drawButton(control_panel_, legFootButtonRect(leg, 2), "R", cv::Scalar(150, 150, 255));
    }

    // Tripod-group boxes: legs 0,3,4 (same group rFWD/rFExt act on) each get
    // a green box, legs 1,2,5 (lFWD/lFExt's group) each get a red box. The
    // two groups' legs are interleaved across the grid rather than
    // spatially clustered, so each leg's block is boxed individually
    // rather than drawing one box per group.
    constexpr int kBoxPad = 5;
    auto drawLegBox = [&](int leg, const cv::Scalar& color) {
        cv::Rect box = legBlockRect(leg);
        box.x -= kBoxPad;
        box.y -= kBoxPad;
        box.width += 2 * kBoxPad;
        box.height += 2 * kBoxPad;
        cv::rectangle(control_panel_, box, color, 2);
    };
    for (int leg : {0, 3, 4}) drawLegBox(leg, cv::Scalar(0, 255, 0));
    for (int leg : {1, 2, 5}) drawLegBox(leg, cv::Scalar(0, 0, 255));

    // All-feet extend/retract shortcuts, plus all-hips extend
    drawButton(control_panel_, extendAllFeetRect(), "EXTEND ALL", cv::Scalar(150, 255, 150));
    drawButton(control_panel_, retractAllFeetRect(), "RETRACT ALL", cv::Scalar(150, 150, 255));
    drawButton(control_panel_, extendAllHipsRect(), "EXTEND ALL HIPS", cv::Scalar(150, 200, 255));

    // Tripod-gait step-forward sequence
    bool step_running = step_forward_running_;
    bool third_running = extend_third_running_;
    bool step1_running = step1_running_;
    bool step2_running = step2_running_;
    bool home_running = home_running_;
    bool step_paused = step_forward_paused_;
    // Any of STEP FWD / EXTEND 1/3 / STEP1 / STEP2 / HOME running sends
    // commands from its own thread, so every other manual gait control grays
    // out and is ignored (see handleManualControlClick) while any one is in
    // flight.
    bool gait_busy = step_running || third_running || step1_running || step2_running || home_running;
    drawButton(control_panel_, stepForwardRect(), "STEP FWD",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(0, 165, 255));
    std::string pause_label = step_paused ? "RESUME" : "PAUSE";
    cv::Scalar pause_color = !step_running ? cv::Scalar(90, 90, 90)
                            : step_paused  ? cv::Scalar(100, 200, 100)
                                           : cv::Scalar(0, 165, 255);
    drawButton(control_panel_, stepForwardPauseRect(), pause_label, pause_color);

    // EXTEND 1/3: force-retract all feet, then extend to 1/3 travel
    drawButton(control_panel_, extendThirdRect(), "EXTEND 1/3 FROM RETRACTED",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(200, 130, 0));

    // rFWD/lFWD: extend one tripod group's hips (0,3,4 / 1,2,5)
    drawButton(control_panel_, rightForwardRect(), "rFWD",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(150, 200, 255));
    drawButton(control_panel_, leftForwardRect(), "lFWD",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(150, 200, 255));

    // rFExt/lFExt: move one tripod group's feet (0,3,4 / 1,2,5) to mid
    drawButton(control_panel_, rightFootMidRect(), "rFExt",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(0, 200, 255));
    drawButton(control_panel_, leftFootMidRect(), "lFExt",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(0, 200, 255));

    // STEP1/STEP2: 7-phase reset-and-step sequence for tripod group 0,3,4 /
    // 1,2,5 respectively - see runGaitStep().
    drawButton(control_panel_, step1Rect(), "STEP1",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(255, 140, 0));
    drawButton(control_panel_, step2Rect(), "STEP2",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(255, 140, 0));

    // HOME: re-runs the startup homing sequence on demand - see runHome().
    drawButton(control_panel_, homeRect(), "HOME",
               gait_busy ? cv::Scalar(120, 120, 120) : cv::Scalar(0, 140, 255));
}

bool GUIHandler::handleManualControlClick(int x, int y) {
    const cv::Point p(x, y);

    // PAUSE/RESUME and the motors toggle stay live even while STEP FWD is
    // running (motors toggle doubles as an emergency stop).
    if (stepForwardPauseRect().contains(p)) {
        if (step_forward_running_) togglePauseStepForward();
        return true;
    }

    if (motorsToggleRect().contains(p)) {
        bool new_state = !state_->steppers_enabled;
        if (stepper_) stepper_->setMotorsEnabled(new_state);
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = new_state ? "Motors enabled" : "Motors disabled";
        return true;
    }

    if (step_forward_running_ || extend_third_running_ || step1_running_ || step2_running_ || home_running_) {
        // STEP FWD / EXTEND 1/3 / STEP1 / STEP2 / HOME send commands from
        // their own thread; ignore every other manual control (including
        // each other) while any one is in flight so nothing races it.
        return true;
    }

    for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
        if (legHipButtonRect(leg, 0).contains(p)) {  // "E"
            hipExtend(leg);
            return true;
        }
        if (legHipButtonRect(leg, 1).contains(p)) {
            if (stepper_) stepper_->moveLegToMid(leg);
            return true;
        }
        if (legHipButtonRect(leg, 2).contains(p)) {  // "R"
            hipRetract(leg);
            return true;
        }
        if (legFootButtonRect(leg, 0).contains(p)) {
            if (stepper_) stepper_->extendActuator(leg);
            return true;
        }
        if (legFootButtonRect(leg, 1).contains(p)) {
            if (stepper_) stepper_->moveActuatorToMid(leg);
            return true;
        }
        if (legFootButtonRect(leg, 2).contains(p)) {
            if (stepper_) stepper_->retractActuator(leg);
            return true;
        }
    }

    if (extendAllFeetRect().contains(p)) {
        if (stepper_) stepper_->extendAllActuators();
        return true;
    }
    if (retractAllFeetRect().contains(p)) {
        if (stepper_) stepper_->retractAllActuators();
        return true;
    }

    if (extendAllHipsRect().contains(p)) {
        // Loop hipExtend() per-leg rather than StepperController::
        // moveAllForward() (raw "FA") - moveAllForward() drives every hip's
        // H-bridge the same physical direction (Forward), but leg 2 is the
        // one leg where kHipExtendIsBack is true, so Forward is leg 2's
        // RETRACT direction. A raw FA would extend 5 legs and retract leg
        // 2 - see the hexapod-extend-third-feature/hexapod-step-forward-
        // feature memories for the same trap hit earlier this session.
        for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
            hipExtend(leg);
        }
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = "Extending all hips";
        return true;
    }

    if (stepForwardRect().contains(p)) {
        startStepForward();
        return true;
    }

    if (extendThirdRect().contains(p)) {
        startExtendThird();
        return true;
    }

    if (step1Rect().contains(p)) {
        startStep1();
        return true;
    }

    if (step2Rect().contains(p)) {
        startStep2();
        return true;
    }

    if (homeRect().contains(p)) {
        startHome();
        return true;
    }

    if (rightForwardRect().contains(p)) {
        hipExtend(0);
        hipExtend(3);
        hipExtend(4);
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = "rFWD: extending hips 0,3,4";
        return true;
    }

    if (leftForwardRect().contains(p)) {
        hipExtend(1);
        hipExtend(2);
        hipExtend(5);
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = "lFWD: extending hips 1,2,5";
        return true;
    }

    if (rightFootMidRect().contains(p)) {
        if (stepper_) {
            stepper_->moveActuatorToMid(0);
            stepper_->moveActuatorToMid(3);
            stepper_->moveActuatorToMid(4);
        }
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = "rFExt: feet 0,3,4 to mid";
        return true;
    }

    if (leftFootMidRect().contains(p)) {
        if (stepper_) {
            stepper_->moveActuatorToMid(1);
            stepper_->moveActuatorToMid(2);
            stepper_->moveActuatorToMid(5);
        }
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = "lFExt: feet 1,2,5 to mid";
        return true;
    }

    return false;
}

void GUIHandler::sleepPausable(std::chrono::milliseconds total) {
    constexpr auto kTick = std::chrono::milliseconds(100);
    auto remaining = total;
    while (remaining > std::chrono::milliseconds::zero()) {
        if (step_forward_paused_) {
            // Hold elapsed time flat - the physical move already in flight
            // finishes on the Mega's own timer regardless, so pausing here
            // just delays sending the *next* phase's commands.
            std::this_thread::sleep_for(kTick);
            continue;
        }
        auto slice = std::min(kTick, remaining);
        std::this_thread::sleep_for(slice);
        remaining -= slice;
    }
}

void GUIHandler::startStepForward() {
    if (step_forward_running_ || extend_third_running_ || home_running_) return;
    if (step_forward_thread_.joinable()) step_forward_thread_.join();  // reap a finished run
    step_forward_paused_ = false;
    step_forward_thread_ = std::thread(&GUIHandler::runStepForward, this);
}

void GUIHandler::togglePauseStepForward() {
    step_forward_paused_ = !step_forward_paused_;
    std::lock_guard<std::mutex> lock(state_->message_mutex);
    state_->status_message = step_forward_paused_ ? "Step forward paused" : "Step forward resumed";
}

// Step-forward sequence, rewritten 2026-09-04 (6th rewrite this session) to
// a much simpler 4-phase version:
//
// 1. Hips 2,3 retract (concurrently)
// 2. Hips 4,5 retract (concurrently)
// 3. All 6 feet retract (retractAllActuators(), single "RA" command)
// 4. All 6 hips extend (hipExtend() per leg, looped - see below)
//
// Legs 0,1 get no hip retract (only 2,3,4,5 do, in phases 1-2) but DO get a
// hip extend in phase 4 along with everything else, and DO get their foot
// retracted in phase 3 along with everything else - unlike every prior
// revision this session, this version does not try to keep 0,1 symmetric
// with or excluded from the others; implemented literally as specified.
//
// Phase 4 loops hipExtend(leg) for leg 0..5 individually rather than using
// StepperController::moveAllForward() (raw "FA" command): moveAllForward()
// drives every hip's H-bridge the same physical direction (Forward), but
// leg 2 is the one leg where kHipExtendIsBack is true - Forward is leg 2's
// RETRACT direction, not extend. A raw FA would extend 5 legs and retract
// leg 2. hipExtend() applies the per-leg correction (see kHipExtendIsBack)
// so all 6 legs actually extend. Phase 3 has no equivalent concern -
// retractAllActuators()/"RA" is safe because there's no per-leg foot
// polarity correction table (unlike hips, see extendActuator/
// retractActuator above - no kFootExtendIsBack-style table exists).
//
// Wait times: MAX_HIP_ON_MS (2500ms, kHipTravel) after a hip retract/extend
// phase, MAX_ACTUATOR_RETRACT_ON_MS (2500ms, kFootRetractTravel) after the
// all-feet retract - see mega_stepper_controller.ino /
// hexapod-startup-routine-status memory for where these Mega-side
// constants come from. Runs on step_forward_thread_ (see
// startStepForward()); PAUSE/RESUME toggles step_forward_paused_, which
// sleepPausable() checks between ticks.
void GUIHandler::runStepForward() {
    if (!stepper_) return;
    step_forward_running_ = true;

    constexpr auto kHipTravel          = std::chrono::milliseconds(2500);
    constexpr auto kFootRetractTravel  = std::chrono::milliseconds(2500);

    auto setStatus = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = msg;
    };

    std::cout << "[GUIHandler] STEP FWD: starting sequence" << std::endl;

    setStatus("Step forward: retracting hips 2,3");
    hipRetract(2);
    hipRetract(3);
    sleepPausable(kHipTravel);

    setStatus("Step forward: retracting hips 4,5");
    hipRetract(4);
    hipRetract(5);
    sleepPausable(kHipTravel);

    setStatus("Step forward: retracting all feet");
    stepper_->retractAllActuators();
    sleepPausable(kFootRetractTravel);

    setStatus("Step forward: extending all hips");
    for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
        hipExtend(leg);
    }
    sleepPausable(kHipTravel);

    setStatus("Step forward complete");
    std::cout << "[GUIHandler] STEP FWD: sequence complete" << std::endl;
    step_forward_running_ = false;
}

void GUIHandler::startExtendThird() {
    if (step_forward_running_ || extend_third_running_ || home_running_) return;
    if (extend_third_thread_.joinable()) extend_third_thread_.join();  // reap a finished run
    extend_third_thread_ = std::thread(&GUIHandler::runExtendThird, this);
}

// Forces all 6 feet to a known fully-retracted state, then extends for
// exactly 1/3 of the full extend travel time before an explicit stop
// command cuts the move off early - there's no Mega command for an
// arbitrary fractional move (only full E/R and the fixed-half M<act>), so
// this is timed and stopped from the host side. Retracting first means the
// result doesn't depend on trusting the app's inferred idea of wherever the
// feet currently are - see the position-tracking discussion this session
// (no position sensors anywhere; inferred state can go stale after a Mega
// reset or an interrupted move). No pause/resume - not requested, and the
// whole sequence is short (~3.3s at current timings).
void GUIHandler::runExtendThird() {
    if (!stepper_) return;
    extend_third_running_ = true;

    constexpr auto kFootRetractTravel = std::chrono::milliseconds(2500);  // MAX_ACTUATOR_RETRACT_ON_MS
    constexpr auto kFootExtendThirdTravel = std::chrono::milliseconds(2500 / 3);  // 1/3 of MAX_ACTUATOR_EXTEND_ON_MS

    auto setStatus = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = msg;
    };

    std::cout << "[GUIHandler] EXTEND 1/3: starting" << std::endl;

    setStatus("Extend 1/3: retracting all feet");
    stepper_->retractAllActuators();
    std::this_thread::sleep_for(kFootRetractTravel);

    setStatus("Extend 1/3: extending all feet to 1/3");
    stepper_->extendAllActuators();
    std::this_thread::sleep_for(kFootExtendThirdTravel);
    stepper_->stopAllActuators();

    setStatus("Extend 1/3 complete");
    std::cout << "[GUIHandler] EXTEND 1/3: complete" << std::endl;
    extend_third_running_ = false;
}

void GUIHandler::startStep1() {
    if (step_forward_running_ || extend_third_running_ || step1_running_ || step2_running_ || home_running_) return;
    if (step1_thread_.joinable()) step1_thread_.join();  // reap a finished run
    step1_thread_ = std::thread(&GUIHandler::runGaitStep, this,
                                 std::array<int, 3>{0, 3, 4}, std::ref(step1_running_), "STEP1");
}

void GUIHandler::startStep2() {
    if (step_forward_running_ || extend_third_running_ || step1_running_ || step2_running_ || home_running_) return;
    if (step2_thread_.joinable()) step2_thread_.join();  // reap a finished run
    step2_thread_ = std::thread(&GUIHandler::runGaitStep, this,
                                 std::array<int, 3>{1, 2, 5}, std::ref(step2_running_), "STEP2");
}

// STEP1/STEP2 shared 9-phase sequence, at the user's request, for one tripod
// group (legs = {0,3,4} for STEP1, {1,2,5} for STEP2 - "the other group"
// below is whichever of those two isn't `legs`):
//   1. All 6 feet + all 6 hips to mid (concurrently)
//   2. This group's feet retract
//   3. This group's hips retract
//   4. This group's feet extend
//   4.5. The other group's feet retract
//   5. This group's hips extend
//   6. This group's feet retract
//   7. This group's hips to mid
//   8. All 6 feet to mid
// Reuses the same per-leg calls the manual grid buttons and STEP FWD use:
// hipExtend()/hipRetract() apply the per-leg polarity correction (see
// kHipExtendIsBack) for hip phases, while foot phases call
// extendActuator/retractActuator directly (no such table exists for feet).
// Travel times mirror STEP FWD/EXTEND 1/3: full hip/foot moves take
// MAX_HIP_ON_MS/MAX_ACTUATOR_*_ON_MS (2500ms); mid moves auto-stop on the
// Mega sooner (~1s hip, ~1.25s foot per stepper_controller.h's protocol
// comment). No pause/resume - not requested, unlike STEP FWD's sleepPausable.
void GUIHandler::runGaitStep(std::array<int, 3> legs, std::atomic<bool>& running_flag, std::string label) {
    if (!stepper_) return;
    running_flag = true;

    constexpr auto kHipMidTravel  = std::chrono::milliseconds(1000);
    constexpr auto kFootMidTravel = std::chrono::milliseconds(1250);
    constexpr auto kHipTravel     = std::chrono::milliseconds(2500);
    constexpr auto kFootTravel    = std::chrono::milliseconds(2500);

    // Per-leg fix, 2026-09-08: the manual mid buttons (H4/H5, ~720ms solo -
    // see HALF_HIP_ON_MS_PER_LEG in mega_stepper_controller.ino) land hips 4
    // and 5 correctly, but this shared STEP1/STEP2 sequence drives each of
    // them concurrently with the other 2 legs in its tripod group in the
    // "hips to mid" phase below - shared current draw slows their actual
    // travel, so the same 720ms leaves them short of mid (too far
    // extended). Leg 4 only ever appears in STEP1's group ({0,3,4}) and leg
    // 5 only in STEP2's ({1,2,5}), and the two never share a call, so this
    // table naturally applies leg 4's override only during STEP1 and leg
    // 5's only during STEP2. Confirmed by the user (2026-09-08, leg 4) that
    // the manual buttons are correct as-is - do not change
    // HALF_HIP_ON_MS_PER_LEG. Fixed here with a host-timed retract (K<leg>
    // stop) run ~20% longer than the Mega's normal per-leg mid duration,
    // instead of H<leg>. Leg 4's value is confirmed working; leg 5 reuses
    // the same 20% guess as a starting point and may need further
    // on-hardware tuning. 0 = no override, use the Mega's own H<leg>.
    constexpr std::chrono::milliseconds kHipConcurrentMidRetract[StepperController::kNumLegs] = {
        std::chrono::milliseconds(0), std::chrono::milliseconds(0),
        std::chrono::milliseconds(0), std::chrono::milliseconds(0),
        std::chrono::milliseconds(864), // leg 4 (STEP1) - 720ms * 1.2, confirmed working
        std::chrono::milliseconds(864), // leg 5 (STEP2) - 720ms * 1.2, starting guess
    };

    // The other tripod group - whichever 3 legs aren't in `legs` - used by
    // phase 4.5 below.
    std::array<int, 3> other_legs;
    {
        int idx = 0;
        for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
            bool in_group = false;
            for (int gl : legs) if (gl == leg) { in_group = true; break; }
            if (!in_group) other_legs[idx++] = leg;
        }
    }

    auto setStatus = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = label + ": " + msg;
    };

    std::cout << "[GUIHandler] " << label << ": starting sequence" << std::endl;

    setStatus("all feet + hips to mid");
    for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
        stepper_->moveActuatorToMid(leg);
        stepper_->moveLegToMid(leg);
    }
    std::this_thread::sleep_for(std::max(kHipMidTravel, kFootMidTravel));

    setStatus("feet retract");
    for (int leg : legs) stepper_->retractActuator(leg);
    std::this_thread::sleep_for(kFootTravel);

    setStatus("hips retract");
    for (int leg : legs) hipRetract(leg);
    std::this_thread::sleep_for(kHipTravel);

    setStatus("feet extend");
    for (int leg : legs) stepper_->extendActuator(leg);
    std::this_thread::sleep_for(kFootTravel);

    setStatus("other group feet retract");
    for (int leg : other_legs) stepper_->retractActuator(leg);
    std::this_thread::sleep_for(kFootTravel);

    setStatus("hips extend");
    for (int leg : legs) hipExtend(leg);
    std::this_thread::sleep_for(kHipTravel);

    setStatus("feet retract");
    for (int leg : legs) stepper_->retractActuator(leg);
    std::this_thread::sleep_for(kFootTravel);

    setStatus("hips to mid");
    int override_leg = -1;
    for (int leg : legs) {
        auto retract_time = kHipConcurrentMidRetract[leg];
        if (retract_time.count() > 0) {
            override_leg = leg;  // at most one of legs 4/5 per call - see table comment above
            hipRetract(leg);     // host-timed, stopped below via K<leg>
        } else {
            stepper_->moveLegToMid(leg);
        }
    }
    if (override_leg >= 0) {
        auto retract_time = kHipConcurrentMidRetract[override_leg];
        std::this_thread::sleep_for(retract_time);
        stepper_->stopHip(override_leg);
        if (kHipMidTravel > retract_time) {
            std::this_thread::sleep_for(kHipMidTravel - retract_time);
        }
    } else {
        std::this_thread::sleep_for(kHipMidTravel);
    }

    setStatus("all feet to mid");
    for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
        stepper_->moveActuatorToMid(leg);
    }
    std::this_thread::sleep_for(kFootMidTravel);

    setStatus("complete");
    std::cout << "[GUIHandler] " << label << ": sequence complete" << std::endl;
    running_flag = false;
}

void GUIHandler::startHome() {
    if (step_forward_running_ || extend_third_running_ || step1_running_ || step2_running_ || home_running_) return;
    if (home_thread_.joinable()) home_thread_.join();  // reap a finished run
    home_thread_ = std::thread(&GUIHandler::runHome, this);
}

// Re-runs the startup homing sequence from main.cpp on demand. No position
// sensors exist (see mega_stepper_controller.ino), so each step blocks for
// the full/half travel time before the next command - this is what lets
// hipLastDir/actuatorLastDir be trusted for the mid moves in the last step:
//   1. All feet retract, then extend, to a known full-extend stop.
//   2. Hips driven to a known stop (0/1 forward, 2-5 back) purely to
//      establish hipLastDir so the mid move below can infer direction.
//   3. All hips to mid.
// No pause/resume - not requested.
void GUIHandler::runHome() {
    if (!stepper_) return;
    home_running_ = true;

    auto setStatus = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = "HOME: " + msg;
    };

    std::cout << "[GUIHandler] HOME: starting" << std::endl;

    setStatus("retracting all feet");
    stepper_->retractAllActuators();
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));

    setStatus("extending all feet");
    stepper_->extendAllActuators();
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));

    setStatus("driving hips to known stops");
    stepper_->moveLegForward(0);
    stepper_->moveLegForward(1);
    stepper_->moveLegBack(2);
    stepper_->moveLegBack(3);
    stepper_->moveLegBack(4);
    stepper_->moveLegBack(5);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));

    setStatus("hips to mid");
    for (int leg = 0; leg < StepperController::kNumLegs; leg++) {
        stepper_->moveLegToMid(leg);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1080));

    setStatus("complete");
    std::cout << "[GUIHandler] HOME: complete" << std::endl;
    home_running_ = false;
}

void GUIHandler::handleMouseClick(int event, int x, int y) {
    if (event != cv::EVENT_LBUTTONDOWN) return;
    if (y < actual_display_height_ + stats_height_) return;  // click in video or stats area, ignore

    const int panel_y = y - actual_display_height_ - stats_height_;
    const int btn_w = 130, btn_h = 30, btn_y = 20, btn_gap = 8, btn_x0 = 10;

    if (cv::Rect(btn_x0,                       btn_y, btn_w, btn_h).contains(cv::Point(x, panel_y))) {
        state_->paused = !state_->paused;
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = state_->paused ? "Processing paused" : "Processing resumed";
        return;
    }
    if (cv::Rect(btn_x0 + 4*(btn_w + btn_gap), btn_y, btn_w, btn_h).contains(cv::Point(x, panel_y))) {
    state_->trigger_enabled = !state_->trigger_enabled;
    std::lock_guard<std::mutex> lock(state_->message_mutex);
    state_->status_message = state_->trigger_enabled ? "Auto-trigger ON" : "Auto-trigger OFF";
    return;
}
    if (cv::Rect(btn_x0 +   btn_w + btn_gap,   btn_y, btn_w, btn_h).contains(cv::Point(x, panel_y))) {
        state_->save_frame = true;
        return;
    }
    if (cv::Rect(btn_x0 + 2*(btn_w + btn_gap), btn_y, btn_w, btn_h).contains(cv::Point(x, panel_y))) {
        state_->frame_queue.clear();
        std::lock_guard<std::mutex> lock(state_->message_mutex);
        state_->status_message = "Frame queue cleared";
        return;
    }
    if (cv::Rect(btn_x0 + 3*(btn_w + btn_gap), btn_y, btn_w, btn_h).contains(cv::Point(x, panel_y))) {
        state_->running = false;
        return;
    }

    if (handleManualControlClick(x, panel_y)) return;
}

void GUIHandler::mouseCallback(int event, int x, int y, int flags, void* userdata) {
    GUIHandler* gui = static_cast<GUIHandler*>(userdata);
    gui->handleMouseClick(event, x, y);
}

void GUIHandler::displayFrame(const cv::Mat& frame) {
    if (frame.empty()) return;

    // Compute display height preserving aspect ratio
    actual_display_height_ = frame.rows * frame_display_width_ / frame.cols;

    // Left panel: camera feed (both stereo cameras, stitched side by side).
    // Classification-result overlay removed at user request - the result
    // still appears as text in the control panel below (see
    // drawManualControlPanel's "CLASSIFICATION:" readout).
    cv::Mat left;
    cv::resize(frame, left, cv::Size(frame_display_width_, actual_display_height_));

    cv::putText(left, "Camera Feed", cv::Point(10, actual_display_height_ - 10),
               cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(200, 200, 200), 1);

    // Right panel: difference view
    cv::Mat right;
    cv::Mat diff_image;
    if (state_->diff_image_queue.pop(diff_image, 0) && !diff_image.empty()) {
        cv::resize(diff_image, right, cv::Size(frame_display_width_, actual_display_height_));
    } else {
        right = cv::Mat(actual_display_height_, frame_display_width_, CV_8UC3, cv::Scalar(30, 30, 30));
        cv::putText(right, "Waiting for diff...",
                   cv::Point(frame_display_width_ / 2 - 90, actual_display_height_ / 2),
                   cv::FONT_HERSHEY_SIMPLEX, 0.6, cv::Scalar(100, 100, 100), 1);
    }
    cv::putText(right, "Difference View", cv::Point(10, actual_display_height_ - 10),
               cv::FONT_HERSHEY_SIMPLEX, 0.5, cv::Scalar(200, 200, 200), 1);

    // Stats strip: snap interval under left, processing time under right
    const int total_width = frame_display_width_ * 2;
    cv::Mat stats_row(stats_height_, total_width, CV_8UC3, cv::Scalar(40, 40, 40));
    const cv::Scalar stats_color(220, 220, 220);

    char snap_buf[64], proc_buf[64];
    snprintf(snap_buf, sizeof(snap_buf), "Snap interval: %d ms", state_->snap_interval_ms.load());
    snprintf(proc_buf, sizeof(proc_buf), "Processing time: %d ms", state_->processing_time_ms.load());
    cv::putText(stats_row, snap_buf, cv::Point(10, 20),
                cv::FONT_HERSHEY_SIMPLEX, 0.5, stats_color, 1);
    cv::putText(stats_row, proc_buf, cv::Point(frame_display_width_ + 10, 20),
                cv::FONT_HERSHEY_SIMPLEX, 0.5, stats_color, 1);

    // Composite: video row, stats strip, control panel
    cv::Mat composite(actual_display_height_ + stats_height_ + panel_height_, total_width, CV_8UC3);
    left.copyTo(composite(cv::Rect(0, 0, frame_display_width_, actual_display_height_)));
    right.copyTo(composite(cv::Rect(frame_display_width_, 0, frame_display_width_, actual_display_height_)));
    stats_row.copyTo(composite(cv::Rect(0, actual_display_height_, total_width, stats_height_)));

    updateControlPanel();
    control_panel_.copyTo(composite(cv::Rect(0, actual_display_height_ + stats_height_, total_width, panel_height_)));

    cv::imshow(window_name_, composite);
}

void GUIHandler::processEvents() {
    int key = cv::waitKey(1);

    if (key == 27) { // ESC key
        state_->running = false;
    } else if (key == 'p' || key == 'P') {
        state_->paused = !state_->paused;
    } else if (key == 'c' || key == 'C') {
        state_->save_frame = true;
    }
}

void GUIHandler::cleanup() {
    // Let an in-flight STEP FWD / EXTEND 1/3 finish rather than abandoning
    // the hexapod mid-move; unpause STEP FWD first so it can't be stuck
    // waiting forever (EXTEND 1/3 has no pause to clear).
    step_forward_paused_ = false;
    if (step_forward_thread_.joinable()) step_forward_thread_.join();
    if (extend_third_thread_.joinable()) extend_third_thread_.join();
    if (step1_thread_.joinable()) step1_thread_.join();
    if (step2_thread_.joinable()) step2_thread_.join();
    if (home_thread_.joinable()) home_thread_.join();

    cv::destroyAllWindows();
    std::cout << "GUI cleaned up" << std::endl;
}
