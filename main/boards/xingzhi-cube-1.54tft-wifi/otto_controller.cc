/*
    Otto Robot Controller for Xingzhi Cube 1.54 TFT
*/

#include <cJSON.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_heap_caps.h>
#include <nvs.h>

#include <cstring>

#include "application.h"
#include "board.h"
#include "display.h"
#include "config.h"
#include "mcp_server.h"
#include "otto_movements.h"
#include "sdkconfig.h"
#include "settings.h"

#define TAG "OttoController"

class OttoController {
private:
    Otto otto_;
    TaskHandle_t action_task_handle_ = nullptr;
    QueueHandle_t action_queue_;
    bool is_action_in_progress_ = false;
    int idle_no_action_ticks_ = 0;
    int64_t idle_timeout_ms_ = 3600000;
    static constexpr int LOOP_IDLE_INCREMENT_MS = 20;
    bool idle_mode_ = false;

    bool is_charging_mode_ = false;

    struct OttoActionParams {
        int action_type;
        int steps;
        int speed;
        int direction;
        int amount;
    };

    enum ActionType {
        ACTION_DOG_WALK = 1,
        ACTION_DOG_WALK_BACK = 2,
        ACTION_DOG_TURN_LEFT = 3,
        ACTION_DOG_TURN_RIGHT = 4,
        ACTION_DOG_SIT_DOWN = 5,
        ACTION_DOG_LIE_DOWN = 6,
        ACTION_DOG_JUMP = 7,
        ACTION_DOG_BOW = 8,
        ACTION_DOG_DANCE = 9,
        ACTION_DOG_WAVE_RIGHT_FOOT = 10,
        ACTION_DOG_DANCE_4_FEET = 11,
        ACTION_DOG_SWING = 12,
        ACTION_DOG_STRETCH = 13,
        ACTION_DOG_SCRATCH = 14,
        ACTION_WALK = 15,
        ACTION_TURN = 16,
        ACTION_JUMP = 17,
        ACTION_BEND = 18,
        ACTION_HOME = 19,
        ACTION_DELAY = 20,
        ACTION_DOG_JUMP_HAPPY = 21,
        ACTION_DOG_WAG_TAIL = 22,
        ACTION_DOG_ROLL_OVER = 23,
        ACTION_DOG_PLAY_DEAD = 24,
        ACTION_DOG_SHAKE_PAW = 25,
        ACTION_DOG_SIDESTEP = 26,
        ACTION_DOG_PUSHUP = 27,
        ACTION_DOG_BALANCE = 28,
        ACTION_DOG_TOILET = 29,
        ACTION_DOG_STAND_UP = 30
    };

    void CheckChargingMode() {
        if (is_charging_mode_) {
            ESP_LOGI(TAG, "Charging mode active - movements blocked");
        }
    }

    static void ActionTask(void* arg) {
        OttoController* controller = static_cast<OttoController*>(arg);
        OttoActionParams params;

        ESP_LOGI(TAG, "ActionTask started! Attaching servos...");
        controller->otto_.AttachServos();
        ESP_LOGI(TAG, "Servos attached successfully");

        while (true) {
            if (xQueueReceive(controller->action_queue_, &params, pdMS_TO_TICKS(100)) == pdTRUE) {
                ESP_LOGI(TAG, "Executing action: type=%d, steps=%d, speed=%d",
                         params.action_type, params.steps, params.speed);
                controller->is_action_in_progress_ = true;
                controller->idle_no_action_ticks_ = 0;

                if (controller->idle_mode_) {
                    ESP_LOGI(TAG, "Waking up from idle - re-attaching servos");
                    auto display = Board::GetInstance().GetDisplay();
                    if (display) {
                        display->SetPowerSaveMode(false);
                    }
                    auto backlight = Board::GetInstance().GetBacklight();
                    if (backlight) {
                        backlight->RestoreBrightness();
                    }
                    controller->otto_.AttachServos();
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
                controller->idle_mode_ = false;

                switch (params.action_type) {
                    case ACTION_DOG_WALK:
                        controller->otto_.DogWalk(params.steps, params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_WALK_BACK:
                        controller->otto_.DogWalkBack(params.steps, params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_TURN_LEFT:
                        controller->otto_.DogTurnLeft(params.steps, params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_TURN_RIGHT:
                        controller->otto_.DogTurnRight(params.steps, params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_SIT_DOWN:
                        controller->otto_.DogSitDown(params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_LIE_DOWN:
                        controller->otto_.DogLieDown(params.speed);
                        break;
                    case ACTION_DOG_JUMP:
                        {
                            auto display = Board::GetInstance().GetDisplay();
                            if (display) display->SetEmotion("angry");
                            controller->otto_.DogJump(params.speed);
                            controller->otto_.WagTail(3, 100);
                            if (display) display->SetEmotion("neutral");
                        }
                        break;
                    case ACTION_DOG_JUMP_HAPPY:
                        {
                            auto display = Board::GetInstance().GetDisplay();
                            if (display) display->SetEmotion("happy");
                            controller->otto_.DogJump(params.speed);
                            controller->otto_.WagTail(3, 100);
                            if (display) display->SetEmotion("neutral");
                        }
                        break;
                    case ACTION_DOG_BOW:
                        controller->otto_.DogBow(params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_DANCE:
                        controller->otto_.DogDance(params.steps, params.speed);
                        controller->otto_.WagTail(5, 80);
                        break;
                    case ACTION_DOG_WAVE_RIGHT_FOOT:
                        controller->otto_.DogWaveRightFoot(params.steps, params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_DANCE_4_FEET:
                        controller->otto_.DogDance4Feet(params.steps, params.speed);
                        controller->otto_.WagTail(5, 80);
                        break;
                    case ACTION_DOG_SWING:
                        controller->otto_.DogSwing(params.steps, params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_STRETCH:
                        {
                            auto display = Board::GetInstance().GetDisplay();
                            if (display) display->SetEmotion("sleepy");
                            controller->otto_.DogStretch(params.steps, params.speed);
                            if (display) display->SetEmotion("neutral");
                        }
                        break;
                    case ACTION_DOG_SCRATCH:
                        controller->otto_.DogScratch(params.steps, params.speed);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_DOG_WAG_TAIL:
                        controller->otto_.WagTail(params.steps, params.speed);
                        break;
                    case ACTION_DOG_ROLL_OVER:
                        {
                            auto display = Board::GetInstance().GetDisplay();
                            if (display) display->SetEmotion("excited");
                            controller->otto_.DogLieDown(1000);
                            vTaskDelay(pdMS_TO_TICKS(500));
                            controller->otto_.DogSwing(3, 10);
                            vTaskDelay(pdMS_TO_TICKS(500));
                            controller->otto_.DogLieDown(1000);
                            vTaskDelay(pdMS_TO_TICKS(500));
                            controller->otto_.Home();
                            controller->otto_.WagTail(5, 100);
                            if (display) display->SetEmotion("happy");
                        }
                        break;
                    case ACTION_DOG_PLAY_DEAD:
                        {
                            auto display = Board::GetInstance().GetDisplay();
                            if (display) display->SetEmotion("neutral");
                            controller->otto_.DogLieDown(1000);
                            vTaskDelay(pdMS_TO_TICKS(params.speed * 1000));
                            controller->otto_.DogSitDown(800);
                            vTaskDelay(pdMS_TO_TICKS(500));
                            controller->otto_.Home();
                            if (display) display->SetEmotion("happy");
                        }
                        break;
                    case ACTION_DOG_SHAKE_PAW:
                        controller->otto_.DogShakePaw(params.steps, params.speed);
                        break;
                    case ACTION_DOG_SIDESTEP:
                        controller->otto_.DogSidestep(params.steps, params.speed, params.direction);
                        break;
                    case ACTION_DOG_PUSHUP:
                        {
                            auto display = Board::GetInstance().GetDisplay();
                            if (display) display->SetEmotion("confused");
                            controller->otto_.DogPushup(params.steps, params.speed);
                            vTaskDelay(pdMS_TO_TICKS(500));
                            if (display) display->SetEmotion("happy");
                        }
                        break;
                    case ACTION_DOG_BALANCE:
                        controller->otto_.DogBalance(params.steps, params.speed);
                        break;
                    case ACTION_DOG_TOILET:
                        controller->otto_.DogToilet(params.steps, params.speed);
                        break;
                    case ACTION_DOG_STAND_UP:
                        controller->otto_.StandUp();
                        break;
                    case ACTION_WALK:
                        controller->otto_.Walk(params.steps, params.speed, params.direction);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_TURN:
                        controller->otto_.Turn(params.steps, params.speed, params.direction);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_JUMP:
                        {
                            auto display = Board::GetInstance().GetDisplay();
                            if (display) display->SetEmotion("angry");
                            controller->otto_.Jump(params.steps, params.speed);
                            controller->otto_.WagTail(3, 100);
                            if (display) display->SetEmotion("neutral");
                        }
                        break;
                    case ACTION_BEND:
                        controller->otto_.Bend(params.steps, params.speed, params.direction);
                        controller->otto_.WagTail(3, 100);
                        break;
                    case ACTION_HOME:
                        ESP_LOGI(TAG, "Going Home");
                        controller->otto_.Home();
                        break;
                    case ACTION_DELAY:
                        ESP_LOGI(TAG, "Delay: %d ms", params.speed);
                        vTaskDelay(pdMS_TO_TICKS(params.speed));
                        break;
                    default:
                        ESP_LOGW(TAG, "Unknown action type: %d", params.action_type);
                        break;
                }

                controller->is_action_in_progress_ = false;
                ESP_LOGI(TAG, "Action completed");
                vTaskDelay(pdMS_TO_TICKS(20));
            } else {
                controller->idle_no_action_ticks_ += LOOP_IDLE_INCREMENT_MS;

                if (!controller->idle_mode_ && (controller->idle_no_action_ticks_ % 300000) == 0) {
                    int minutes = controller->idle_no_action_ticks_ / 60000;
                    int timeout_minutes = controller->idle_timeout_ms_ / 60000;
                    ESP_LOGI(TAG, "Idle for %d min (%.1f%% of %d min timeout)",
                             minutes,
                             (controller->idle_no_action_ticks_ * 100.0f) / controller->idle_timeout_ms_,
                             timeout_minutes);
                }

                if (!controller->idle_mode_ && controller->idle_no_action_ticks_ >= controller->idle_timeout_ms_) {
                    int timeout_minutes = controller->idle_timeout_ms_ / 60000;
                    ESP_LOGI(TAG, "Idle timeout reached (%d min). Entering power save.", timeout_minutes);
                    controller->idle_mode_ = true;

                    controller->otto_.DogLieDown(1500);
                    vTaskDelay(pdMS_TO_TICKS(500));

                    auto display = Board::GetInstance().GetDisplay();
                    if (display) {
                        display->SetPowerSaveMode(true);
                    }
                    auto backlight = Board::GetInstance().GetBacklight();
                    if (backlight) {
                        backlight->SetBrightness(0);
                    }

                    ESP_LOGI(TAG, "Position settled, proceeding with servo detach");
                    controller->otto_.DetachServos();
                    ESP_LOGI(TAG, "Servos detached - power saving mode activated");
                }
            }
        }
    }

    void StartActionTaskIfNeeded() {
        if (action_task_handle_ == nullptr) {
            ESP_LOGI(TAG, "Creating ActionTask...");
            BaseType_t result = xTaskCreateWithCaps(ActionTask, "otto_action", 1024 * 3, this,
                                           configMAX_PRIORITIES - 1, &action_task_handle_, MALLOC_CAP_SPIRAM);
            if (result == pdPASS) {
                ESP_LOGI(TAG, "ActionTask created successfully");
            } else {
                ESP_LOGE(TAG, "Failed to create ActionTask!");
                action_task_handle_ = nullptr;
            }
        }
    }

    void QueueAction(int action_type, int steps, int speed, int direction, int amount) {
        ESP_LOGI(TAG, "QueueAction called: type=%d, steps=%d, speed=%d, direction=%d, amount=%d",
                 action_type, steps, speed, direction, amount);

        if (is_charging_mode_) {
            ESP_LOGW(TAG, "Charging mode - action blocked");
            return;
        }

        if (action_queue_ == nullptr) {
            ESP_LOGE(TAG, "Action queue is NULL! Cannot queue action.");
            return;
        }

        OttoActionParams params = {action_type, steps, speed, direction, amount};

        BaseType_t result = xQueueSend(action_queue_, &params, pdMS_TO_TICKS(100));
        if (result == pdTRUE) {
            ESP_LOGI(TAG, "Action queued successfully. Queue space remaining: %d",
                     uxQueueSpacesAvailable(action_queue_));
            StartActionTaskIfNeeded();
        } else {
            ESP_LOGW(TAG, "Queue full, dropping oldest action...");
            OttoActionParams dummy;
            if (xQueueReceive(action_queue_, &dummy, 0) == pdTRUE) {
                ESP_LOGW(TAG, "Dropped action type %d to make room", dummy.action_type);
                result = xQueueSend(action_queue_, &params, pdMS_TO_TICKS(100));
                if (result == pdTRUE) {
                    ESP_LOGI(TAG, "Action queued after dropping oldest");
                    StartActionTaskIfNeeded();
                }
            }
        }
    }

    void LoadTrimsFromNVS() {
        Settings settings("otto_trims", false);

        int left_front = settings.GetInt("left_front", 0);
        int right_front = settings.GetInt("right_front", 0);
        int left_back = settings.GetInt("left_back", 0);
        int right_back = settings.GetInt("right_back", 0);

        ESP_LOGI(TAG, "Loading servo trims from NVS: LF=%d, RF=%d, LB=%d, RB=%d",
                 left_front, right_front, left_back, right_back);

        otto_.SetTrims(left_front, right_front, left_back, right_back);
    }

    void LoadServoHomeFromNVS() {
        nvs_handle_t nvs_handle;
        esp_err_t err = nvs_open("storage", NVS_READONLY, &nvs_handle);
        if (err != ESP_OK) {
            ESP_LOGI(TAG, "No servo calibration found in NVS, using defaults (90)");
            return;
        }

        int32_t lf = 90, rf = 90, lb = 90, rb = 90;

        esp_err_t err_lf = nvs_get_i32(nvs_handle, "servo_lf", &lf);
        esp_err_t err_rf = nvs_get_i32(nvs_handle, "servo_rf", &rf);
        esp_err_t err_lb = nvs_get_i32(nvs_handle, "servo_lb", &lb);
        esp_err_t err_rb = nvs_get_i32(nvs_handle, "servo_rb", &rb);

        nvs_close(nvs_handle);

        // Only apply if at least one value was found
        if (err_lf == ESP_OK || err_rf == ESP_OK || err_lb == ESP_OK || err_rb == ESP_OK) {
            ESP_LOGI(TAG, "Loading servo home positions from NVS: LF=%d RF=%d LB=%d RB=%d",
                (int)lf, (int)rf, (int)lb, (int)rb);
            otto_.ServoInit(lf, rf, lb, rb, 1000);
            ESP_LOGI(TAG, "Servo home positions applied");
        } else {
            ESP_LOGI(TAG, "No servo calibration found in NVS, using defaults (90)");
        }
    }

    void LoadIdleTimeoutFromNVS() {
        nvs_handle_t nvs_handle;
        esp_err_t open_err = nvs_open("otto", NVS_READONLY, &nvs_handle);
        if (open_err != ESP_OK) {
            ESP_LOGI(TAG, "No idle timeout found in NVS, using default (60 minutes)");
            return;
        }

        uint32_t timeout_minutes = 60;
        esp_err_t err = nvs_get_u32(nvs_handle, "idle_timeout", &timeout_minutes);
        nvs_close(nvs_handle);

        if (err == ESP_OK) {
            idle_timeout_ms_ = (int64_t)timeout_minutes * 60 * 1000;
            ESP_LOGI(TAG, "Loaded idle timeout from NVS: %lu minutes (%lld ms)", timeout_minutes, idle_timeout_ms_);
        }
    }

public:
    ~OttoController() {
        if (action_queue_ != nullptr) {
            vQueueDelete(action_queue_);
            action_queue_ = nullptr;
        }
        if (action_task_handle_ != nullptr) {
            vTaskDeleteWithCaps(action_task_handle_);
            action_task_handle_ = nullptr;
        }
        otto_.DetachServos();
        ESP_LOGI(TAG, "OttoController resources cleaned up");
    }

    OttoController() {
        ESP_LOGI(TAG, "Initializing OttoController...");
        ESP_LOGI(TAG, "Servo pins: LF=%d, RF=%d, LB=%d, RB=%d, TAIL=disabled",
                 LEFT_LEG_PIN, RIGHT_LEG_PIN, LEFT_FOOT_PIN, RIGHT_FOOT_PIN);

        otto_.Init(LEFT_LEG_PIN, RIGHT_LEG_PIN, LEFT_FOOT_PIN, RIGHT_FOOT_PIN, -1);
        ESP_LOGI(TAG, "Otto initialized with 4 servos (4 legs, no tail)");

        LoadTrimsFromNVS();
        LoadServoHomeFromNVS();
        LoadIdleTimeoutFromNVS();

        ESP_LOGI(TAG, "Creating action queue (size=10)...");
        action_queue_ = xQueueCreate(10, sizeof(OttoActionParams));

        if (action_queue_ == nullptr) {
            ESP_LOGE(TAG, "FATAL: Failed to create action queue!");
        } else {
            ESP_LOGI(TAG, "Action queue created successfully");
        }

        ESP_LOGI(TAG, "Queuing initial HOME action...");
        QueueAction(ACTION_HOME, 1, 1000, 0, 0);

        RegisterMcpTools();
        ESP_LOGI(TAG, "OttoController initialization complete!");
    }

    // Called by board to set charging state
    void SetChargingMode(bool charging) {
        is_charging_mode_ = charging;
        if (charging) {
            ESP_LOGI(TAG, "Charging mode ON - movements will be blocked");
            // Stop current action and go home
            if (action_queue_ != nullptr) {
                xQueueReset(action_queue_);
            }
            otto_.Home();
        } else {
            ESP_LOGI(TAG, "Charging mode OFF - movements enabled");
        }
    }

    void RegisterMcpTools() {
        auto& mcp_server = McpServer::GetInstance();

        ESP_LOGI(TAG, "Registering Dog Robot MCP Tools...");

        // CONSOLIDATED DOG CONTROL TOOL
        mcp_server.AddTool("self.dog",
            "Robot dog control. ALL movements in ONE tool.\n"
            "Actions: walk_forward, walk_backward, turn_left, turn_right, sit, lie, stand, jump, bow, dance, wave, dance4, swing, stretch, pushup, wag, toilet, stop, home\n"
            "Args:\n"
            "  action: Movement action name\n"
            "  steps: Steps/cycles (1-10, default 3)\n"
            "  speed: Speed in ms (50-500, default 150)",
            PropertyList({
                Property("action", kPropertyTypeString),
                Property("steps", kPropertyTypeInteger, 3, 1, 10),
                Property("speed", kPropertyTypeInteger, 150, 50, 500)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                std::string action = properties["action"].value<std::string>();
                int steps = properties["steps"].value<int>();
                int speed = properties["speed"].value<int>();

                auto display = Board::GetInstance().GetDisplay();

                if (action == "walk_forward" || action == "forward" || action == "walk") {
                    ESP_LOGI(TAG, "Walking forward %d steps", steps);
                    otto_.DogWalk(steps, speed);
                    otto_.WagTail(3, 100);
                    return true;
                }
                else if (action == "walk_backward" || action == "backward" || action == "back") {
                    ESP_LOGI(TAG, "Walking backward %d steps", steps);
                    otto_.DogWalkBack(steps, speed);
                    otto_.WagTail(3, 100);
                    return true;
                }
                else if (action == "turn_left" || action == "left") {
                    ESP_LOGI(TAG, "Turning left %d steps", steps);
                    otto_.DogTurnLeft(steps, speed);
                    otto_.WagTail(3, 100);
                    return true;
                }
                else if (action == "turn_right" || action == "right") {
                    ESP_LOGI(TAG, "Turning right %d steps", steps);
                    otto_.DogTurnRight(steps, speed);
                    otto_.WagTail(3, 100);
                    return true;
                }
                else if (action == "sit" || action == "sit_down") {
                    ESP_LOGI(TAG, "Sitting down");
                    otto_.DogSitDown(speed * 3);
                    return true;
                }
                else if (action == "lie" || action == "lie_down") {
                    ESP_LOGI(TAG, "Lying down");
                    otto_.DogLieDown(speed * 6);
                    return true;
                }
                else if (action == "stand" || action == "stand_up") {
                    ESP_LOGI(TAG, "Standing up");
                    otto_.StandUp();
                    return true;
                }
                else if (action == "jump") {
                    ESP_LOGI(TAG, "Jumping");
                    otto_.DogJump(speed);
                    return true;
                }
                else if (action == "bow") {
                    ESP_LOGI(TAG, "Bowing");
                    otto_.DogBow(speed * 10);
                    return true;
                }
                else if (action == "dance") {
                    ESP_LOGI(TAG, "Dancing %d cycles", steps);
                    if (display) display->SetEmotion("happy");
                    otto_.DogDance(steps, speed);
                    return true;
                }
                else if (action == "wave" || action == "wave_right_foot") {
                    ESP_LOGI(TAG, "Waving paw %d times", steps);
                    otto_.DogWaveRightFoot(steps, speed / 3);
                    return true;
                }
                else if (action == "dance4" || action == "dance_4_feet") {
                    ESP_LOGI(TAG, "Dancing with 4 feet");
                    if (display) display->SetEmotion("happy");
                    otto_.DogDance4Feet(steps, speed * 2);
                    return true;
                }
                else if (action == "swing") {
                    ESP_LOGI(TAG, "Swinging");
                    if (display) display->SetEmotion("happy");
                    otto_.DogSwing(steps, speed / 25);
                    return true;
                }
                else if (action == "stretch" || action == "relax") {
                    ESP_LOGI(TAG, "Stretching");
                    if (display) display->SetEmotion("sleepy");
                    otto_.DogStretch(steps, speed / 10);
                    return true;
                }
                else if (action == "pushup") {
                    ESP_LOGI(TAG, "Doing pushups %d times", steps);
                    if (display) display->SetEmotion("confused");
                    otto_.DogPushup(steps, speed);
                    if (display) display->SetEmotion("happy");
                    return true;
                }
                else if (action == "wag" || action == "wag_tail") {
                    ESP_LOGI(TAG, "Wagging tail");
                    if (display) display->SetEmotion("happy");
                    otto_.WagTail(steps, speed / 1.5);
                    return true;
                }
                else if (action == "toilet") {
                    ESP_LOGI(TAG, "Toilet pose");
                    if (display) display->SetEmotion("embarrassed");
                    otto_.DogToilet(speed * 20, speed);
                    if (display) display->SetEmotion("neutral");
                    return true;
                }
                else if (action == "stop") {
                    ESP_LOGI(TAG, "Stopping all actions");
                    if (action_task_handle_ != nullptr) {
                        vTaskDeleteWithCaps(action_task_handle_);
                        action_task_handle_ = nullptr;
                    }
                    is_action_in_progress_ = false;
                    xQueueReset(action_queue_);
                    otto_.Home();
                    return true;
                }
                else if (action == "home") {
                    ESP_LOGI(TAG, "Going to home position");
                    otto_.Home();
                    return true;
                }
                else {
                    return std::string("{\"success\": false, \"message\": \"Unknown action: ") + action +
                           ". Use: walk_forward/backward, turn_left/right, sit, lie, stand, jump, bow, dance, wave, dance4, swing, stretch, pushup, wag, toilet, stop, home\"}";
                }
            });

        ESP_LOGI(TAG, "Dog Robot MCP tools registered!");
    }

    void ExecuteAction(int action_type, int steps, int speed, int direction, int amount) {
        QueueAction(action_type, steps, speed, direction, amount);
    }

    void StopAll() {
        ESP_LOGI(TAG, "StopAll() called - clearing queue");

        if (action_queue_ != nullptr) {
            xQueueReset(action_queue_);
            ESP_LOGI(TAG, "Queue cleared");
        }

        is_action_in_progress_ = false;
        otto_.Home();

        ESP_LOGI(TAG, "Robot stopped and at home position");
    }

    void SetServoAngle(int servo_id, int angle) {
        otto_.ServoAngleSet(servo_id, angle, 0);
    }

    int GetServoAngle(int servo_id) {
        return otto_.GetServoAngle(servo_id);
    }

    void ApplyServoHome(int lf, int rf, int lb, int rb) {
        ESP_LOGI(TAG, "Applying servo home: LF=%d RF=%d LB=%d RB=%d", lf, rf, lb, rb);
        otto_.ServoInit(lf, rf, lb, rb, 1000);
    }

    void SetIdleTimeout(int64_t timeout_ms) {
        idle_timeout_ms_ = timeout_ms;
        int minutes = timeout_ms / 60000;
        ESP_LOGI(TAG, "Idle timeout set to %d minutes (%lld ms)", minutes, timeout_ms);
    }
};

static OttoController* g_otto_controller = nullptr;

void InitializeOttoController() {
    if (g_otto_controller == nullptr) {
        g_otto_controller = new OttoController();
        ESP_LOGI(TAG, "Otto controller initialized");
    }
}

#ifdef __cplusplus
extern "C" {
#endif

    esp_err_t otto_controller_queue_action(int action_type, int steps, int speed, int direction, int amount) {
        ESP_LOGI(TAG, "Action request: type=%d, steps=%d, speed=%d",
                 action_type, steps, speed);

        if (g_otto_controller == nullptr) {
            ESP_LOGE(TAG, "Otto controller not initialized!");
            return ESP_ERR_INVALID_STATE;
        }

        g_otto_controller->ExecuteAction(action_type, steps, speed, direction, amount);
        return ESP_OK;
    }

    esp_err_t otto_controller_stop_all() {
        ESP_LOGI(TAG, "Stop all requested");

        if (g_otto_controller == nullptr) {
            ESP_LOGE(TAG, "Otto controller not initialized!");
            return ESP_ERR_INVALID_STATE;
        }

        g_otto_controller->StopAll();
        return ESP_OK;
    }

    void otto_controller_set_servo_angle(int servo_id, int angle) {
        if (g_otto_controller == nullptr) {
            ESP_LOGE(TAG, "Otto controller not initialized!");
            return;
        }
        g_otto_controller->SetServoAngle(servo_id, angle);
        ESP_LOGI(TAG, "Servo %d set to %d", servo_id, angle);
    }

    void otto_controller_get_servo_angles(int* angles) {
        if (g_otto_controller == nullptr) {
            ESP_LOGE(TAG, "Otto controller not initialized!");
            return;
        }
        angles[0] = g_otto_controller->GetServoAngle(0);
        angles[1] = g_otto_controller->GetServoAngle(1);
        angles[2] = g_otto_controller->GetServoAngle(2);
        angles[3] = g_otto_controller->GetServoAngle(3);
    }

    void otto_controller_apply_servo_home(int lf, int rf, int lb, int rb) {
        if (g_otto_controller == nullptr) {
            ESP_LOGE(TAG, "Otto controller not initialized!");
            return;
        }
        g_otto_controller->ApplyServoHome(lf, rf, lb, rb);
    }

    void otto_controller_set_charging_mode(bool charging) {
        if (g_otto_controller == nullptr) {
            return;
        }
        g_otto_controller->SetChargingMode(charging);
    }

    void otto_controller_set_idle_timeout(uint32_t timeout_ms) {
        if (g_otto_controller == nullptr) {
            ESP_LOGE(TAG, "Otto controller not initialized!");
            return;
        }
        g_otto_controller->SetIdleTimeout((int64_t)timeout_ms);
    }

#ifdef __cplusplus
}
#endif
