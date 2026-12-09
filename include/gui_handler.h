#ifndef GUI_HANDLER_H
#define GUI_HANDLER_H

#include "shared_data.h"
#include "stepper_controller.h"
#include <opencv2/opencv.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

class GUIHandler {
private:
    std::shared_ptr<AppState> state_;
    const std::string window_name_;
    StepperController* stepper_;
    cv::Mat control_panel_;
    int panel_width_;
    int panel_height_;
    int stats_height_;
    int frame_display_width_;
    int frame_display_height_;
    int actual_display_height_;

    // STEP FWD runs on its own thread (not the GUI thread) so a PAUSE click
    // can be handled while it's mid-sequence. See runStepForward().
    std::thread step_forward_thread_;
    std::atomic<bool> step_forward_running_{false};
    std::atomic<bool> step_forward_paused_{false};

    // EXTEND 1/3 also runs on its own thread (same reasoning as STEP FWD -
    // its retract+partial-extend sequence takes several seconds and would
    // freeze the GUI if run inline). No pause/resume for this one - not
    // requested, and its sequence is short/simple enough not to need it.
    std::thread extend_third_thread_;
    std::atomic<bool> extend_third_running_{false};

    // STEP1 / STEP2 also run on their own threads (same reasoning as STEP
    // FWD/EXTEND 1/3). Each is a 7-phase reset-and-step sequence for one
    // tripod group (STEP1: legs 0,3,4 - STEP2: legs 1,2,5), sharing one
    // implementation (runGaitStep()) since they differ only in which legs
    // move. No pause/resume - not requested.
    std::thread step1_thread_;
    std::thread step2_thread_;
    std::atomic<bool> step1_running_{false};
    std::atomic<bool> step2_running_{false};

    // HOME also runs on its own thread (same reasoning as the other
    // sequences above) - it's the same retract/extend/known-stops/mid
    // startup homing sequence main.cpp runs once at launch, callable again
    // on demand. No pause/resume - not requested.
    std::thread home_thread_;
    std::atomic<bool> home_running_{false};

    // Manual control panel row y-positions (shared by draw + hit-test so
    // button geometry can't drift between the two). Left side: global
    // controls. Right side: per-leg hip/foot grid (see kLegGridCol/RowY).
    static constexpr int kManualToggleRowY = 165;
    static constexpr int kManualActAllRowY = 205;
    static constexpr int kManualGaitRowY   = 245;
    static constexpr int kManualExtendThirdRowY = 285;
    static constexpr int kManualTripodFwdRowY   = 325;
    static constexpr int kManualTripodExtRowY   = 355;
    static constexpr int kManualHomeRowY        = 395;

    // Per-leg hip+foot button grid, positioned right of the manual-control
    // divide to spatially mirror the hexapod viewed from above - see
    // kLegGridPos in gui_handler.cpp for which leg sits in which cell.
    static constexpr int kGridColX[2]  = {650, 840};
    static constexpr int kGridRowY[3]  = {165, 227, 289};
    static constexpr int kGridLabelW   = 22;  // left margin for the "H<n>"/"F<n>" row tag
    static constexpr int kGridBtnW     = 46;
    static constexpr int kGridBtnH     = 22;
    static constexpr int kGridBtnGap   = 4;
    static constexpr int kGridRowGap   = 3;   // vertical gap between a block's hip row and foot row

    // Tripod-group visual stagger: leg 2's block shifts one button width
    // right, leg 3's shifts one button width left, so the two columns
    // visually separate the tripod triangles they belong to (0,3,4 green /
    // 1,2,5 red - see kLegGridPos and the group boxes in
    // drawManualControlPanel in gui_handler.cpp).
    static constexpr int kLegGridXOffset[6] = {0, 0, kGridBtnW, -kGridBtnW, 0, 0};

    // Trackbar variables
    static int confidence_trackbar_value_;
    static int correlation_trackbar_value_;  // ADD THIS LINE
    static void onConfidenceChange(int value, void* userdata);

    void createControlPanel();
    void updateControlPanel();
    void drawButton(cv::Mat& img, const cv::Rect& rect, const std::string& text,
                   const cv::Scalar& color);
    void handleMouseClick(int event, int x, int y);
    static void mouseCallback(int event, int x, int y, int flags, void* userdata);

    // Manual hexapod control panel: geometry helpers (used for both drawing
    // and click hit-testing) plus the draw/click handlers themselves.
    cv::Rect motorsToggleRect() const;
    // which: 0="E", 1=Mid ("M"), 2="R" - hip and foot rows share this
    // ordering/labeling (see gui_handler.cpp). For hips, which raw F/B
    // command "E"/"R" actually sends is per-leg - see hipExtend/hipRetract.
    cv::Rect legHipButtonRect(int leg, int which) const;
    cv::Rect legFootButtonRect(int leg, int which) const;
    // Bounding rect (label + hip row + foot row) for a leg's whole block,
    // used to draw the tripod-group boxes in drawManualControlPanel.
    cv::Rect legBlockRect(int leg) const;
    // Sends the F/B command that makes leg `leg`'s hip do what its "E"/"R"
    // button would (see kHipExtendIsBack in gui_handler.cpp) - shared by
    // the manual buttons and runStepForward() so both use one definition
    // of what "extend"/"retract" means for a given hip.
    void hipExtend(int leg);
    void hipRetract(int leg);
    cv::Rect extendAllFeetRect() const;
    cv::Rect retractAllFeetRect() const;
    cv::Rect extendAllHipsRect() const;
    cv::Rect stepForwardRect() const;
    cv::Rect stepForwardPauseRect() const;
    cv::Rect extendThirdRect() const;
    cv::Rect step1Rect() const;
    cv::Rect step2Rect() const;
    cv::Rect homeRect() const;
    // rFWD/lFWD: extend one tripod group's hips (legs 0,3,4 / 1,2,5) via
    // hipExtend() - same per-leg-corrected call STEP FWD's phase 4 uses.
    cv::Rect rightForwardRect() const;
    cv::Rect leftForwardRect() const;
    // rFExt/lFExt: move one tripod group's feet (legs 0,3,4 / 1,2,5) to mid
    // via moveActuatorToMid() - same per-leg call each leg's "M" foot button
    // uses.
    cv::Rect rightFootMidRect() const;
    cv::Rect leftFootMidRect() const;
    void drawManualControlPanel();
    bool handleManualControlClick(int x, int y);

    // Tripod-gait "step forward" sequence: retract/reposition/extend for
    // foot+hip group {0,3,4}, then foot group {1,2,5}. Hip phases go
    // through hipExtend()/hipRetract() (per-leg corrected), foot phases
    // call extendActuator/retractActuator directly. Launched on
    // step_forward_thread_ (not the GUI thread) so
    // PAUSE/RESUME clicks are handled while it's in flight; while it's
    // running, other manual controls are ignored (see
    // handleManualControlClick) so nothing else can send a command that
    // collides with it.
    void startStepForward();
    void runStepForward();
    void togglePauseStepForward();
    // Sleeps `total`, holding elapsed time flat (not counting down) while
    // step_forward_paused_ is set - used between phases so PAUSE stalls the
    // sequence without cutting a move short.
    void sleepPausable(std::chrono::milliseconds total);

    // EXTEND 1/3: forces all 6 feet to a known fully-retracted state (so the
    // result doesn't depend on trusting wherever they currently are), then
    // extends for exactly 1/3 of the full extend travel time before an
    // explicit stop command cuts it off early (there's no Mega command for
    // an arbitrary fractional move - only full E/R and the fixed-half M).
    void startExtendThird();
    void runExtendThird();

    // STEP1/STEP2 shared implementation - legs is {0,3,4} for STEP1 or
    // {1,2,5} for STEP2, running_flag is step1_running_/step2_running_
    // (cleared on completion), label appears in status-bar messages
    // ("STEP1"/"STEP2"). See gui_handler.cpp for the 7-phase sequence.
    void startStep1();
    void startStep2();
    void runGaitStep(std::array<int, 3> legs, std::atomic<bool>& running_flag, std::string label);

    // HOME: re-runs the startup homing sequence (see main.cpp) on demand -
    // all feet retract then extend to a known full-extend stop, hips driven
    // to known stops (0/1 forward, 2-5 back), then all hips to mid. See
    // runHome() for travel-time details.
    void startHome();
    void runHome();

public:
    GUIHandler(std::shared_ptr<AppState> state, StepperController* stepper);
    ~GUIHandler();

    void initialize();
    void displayFrame(const cv::Mat& frame);
    void processEvents();
    void cleanup();
};

#endif // GUI_HANDLER_H
