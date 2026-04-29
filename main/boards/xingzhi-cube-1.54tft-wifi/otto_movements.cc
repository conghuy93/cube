#include "otto_movements.h"

#include <algorithm>
#include <esp_timer.h>
#include "oscillator.h"
#include "board.h"
#include "display/lcd_display.h"

static const char* TAG = "OttoMovements";

Otto::Otto() {
    is_otto_resting_ = false;
    speed_delay_ = 100;

    action_event_group_ = xEventGroupCreate();
    idle_task_handle_ = nullptr;
    idle_callback_ = nullptr;
    idle_task_running_ = false;

    for (int i = 0; i < SERVO_COUNT; i++) {
        servo_pins_[i] = -1;
        servo_trim_[i] = 0;
        servo_compensate_[i] = 0;
    }

    servo_home_[0] = 90;
    servo_home_[1] = 90;
    servo_home_[2] = 90;
    servo_home_[3] = 90;
}

Otto::~Otto() {
    if (idle_task_handle_ != nullptr) {
        idle_task_running_ = false;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (action_event_group_ != nullptr) {
        vEventGroupDelete(action_event_group_);
        action_event_group_ = nullptr;
    }
    DetachServos();
}

void Otto::Init(int left_front, int right_front, int left_back, int right_back, int tail) {
    servo_pins_[SERVO_LF] = left_front;
    servo_pins_[SERVO_RF] = right_front;
    servo_pins_[SERVO_LB] = left_back;
    servo_pins_[SERVO_RB] = right_back;
    servo_pins_[SERVO_TAIL] = tail;

    ESP_LOGI(TAG, "Initializing Otto with pins: LF=%d, RF=%d, LB=%d, RB=%d, TAIL=%d",
             left_front, right_front, left_back, right_back, tail);

    AttachServos();
    is_otto_resting_ = false;
}

void Otto::AttachServos() {
    ESP_LOGI(TAG, "Attaching servos...");
    for (int i = 0; i < SERVO_COUNT; i++) {
        if (servo_pins_[i] != -1) {
            // Reset GPIO state before LEDC config to avoid pin-mode conflicts
            gpio_reset_pin((gpio_num_t)servo_pins_[i]);
            ESP_LOGI(TAG, "Attaching servo %d to GPIO %d", i, servo_pins_[i]);
            // Servo index i gets fixed LEDC channel (i+1): LF=1, RF=2, LB=3, RB=4, TAIL=5
            servo_[i].Attach(servo_pins_[i], false, (ledc_channel_t)(i + 1));
        }
    }
    ESP_LOGI(TAG, "All servos attached");
}

void Otto::DetachServos() {
    for (int i = 0; i < SERVO_COUNT; i++) {
        if (servo_pins_[i] != -1) {
            servo_[i].Detach();
        }
    }
}

void Otto::SetTrims(int left_front, int right_front, int left_back, int right_back, int tail) {
    servo_trim_[SERVO_LF] = left_front;
    servo_trim_[SERVO_RF] = right_front;
    servo_trim_[SERVO_LB] = left_back;
    servo_trim_[SERVO_RB] = right_back;
    servo_trim_[SERVO_TAIL] = tail;

    for (int i = 0; i < SERVO_COUNT; i++) {
        if (servo_pins_[i] != -1) {
            servo_[i].SetTrim(servo_trim_[i]);
        }
    }
}

void Otto::ServoWrite(int servo_id, float angle) {
    if (servo_id < 0 || servo_id >= SERVO_COUNT || servo_pins_[servo_id] == -1) {
        return;
    }

    angle += servo_compensate_[servo_id] + servo_trim_[servo_id];
    if (angle < 0) angle = 0;
    if (angle > 180) angle = 180;

    if (servo_id == SERVO_RF || servo_id == SERVO_RB) {
        angle = 180 - angle;
    }

    servo_[servo_id].SetPosition(angle);
}

void Otto::ServoAngleSet(int servo_id, float angle, int delay_time) {
    ServoWrite(servo_id, angle);
    if (delay_time > 0) {
        vTaskDelay(pdMS_TO_TICKS(delay_time));
    }
}

int Otto::GetServoAngle(int servo_id) {
    if (servo_id < 0 || servo_id >= SERVO_COUNT || servo_pins_[servo_id] == -1) {
        return 90;
    }

    float angle = servo_[servo_id].GetPosition();
    if (servo_id == SERVO_RF || servo_id == SERVO_RB) {
        angle = 180 - angle;
    }
    angle -= (servo_compensate_[servo_id] + servo_trim_[servo_id]);

    return (int)angle;
}

void Otto::ServoInit(int lf_angle, int rf_angle, int lb_angle, int rb_angle, int delay_time, int tail_angle) {
    ServoAngleSet(SERVO_LF, lf_angle, 0);
    ServoAngleSet(SERVO_RF, rf_angle, 0);
    ServoAngleSet(SERVO_LB, lb_angle, 0);
    ServoAngleSet(SERVO_RB, rb_angle, 0);

    if (servo_pins_[SERVO_TAIL] != -1) {
        ServoAngleSet(SERVO_TAIL, tail_angle, 0);
    }

    if (delay_time > 0) {
        vTaskDelay(pdMS_TO_TICKS(delay_time));
    }

    ESP_LOGI(TAG, "Dog servo initialized - LF:%d RF:%d LB:%d RB:%d TAIL:%d",
             lf_angle, rf_angle, lb_angle, rb_angle, tail_angle);
}

void Otto::ExecuteDogMovement(int lf, int rf, int lb, int rb, int delay_time) {
    ServoAngleSet(SERVO_LF, lf, 0);
    ServoAngleSet(SERVO_RF, rf, 0);
    ServoAngleSet(SERVO_LB, lb, 0);
    ServoAngleSet(SERVO_RB, rb, delay_time);
}

void Otto::MoveToPosition(int target_angles[SERVO_COUNT], int move_time) {
    if (GetRestState() == true) {
        SetRestState(false);
    }

    final_time_ = millis() + move_time;
    if (move_time > 10) {
        for (int i = 0; i < SERVO_COUNT; i++) {
            if (servo_pins_[i] != -1) {
                increment_[i] = (target_angles[i] - servo_[i].GetPosition()) / (move_time / 10.0);
            }
        }

        for (int iteration = 1; millis() < final_time_; iteration++) {
            for (int i = 0; i < SERVO_COUNT; i++) {
                if (servo_pins_[i] != -1) {
                    ServoWrite(i, servo_[i].GetPosition() + increment_[i]);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    } else {
        for (int i = 0; i < SERVO_COUNT; i++) {
            if (servo_pins_[i] != -1) {
                ServoWrite(i, target_angles[i]);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(move_time));
    }

    for (int i = 0; i < SERVO_COUNT; i++) {
        if (servo_pins_[i] != -1) {
            ServoWrite(i, target_angles[i]);
        }
    }
}

void Otto::Home() {
    StandUp();
}

void Otto::StandUp() {
    ESP_LOGI(TAG, "Dog standing up to rest position");

    int current_lf = GetServoAngle(SERVO_LF);
    int current_rf = GetServoAngle(SERVO_RF);
    int current_lb = GetServoAngle(SERVO_LB);
    int current_rb = GetServoAngle(SERVO_RB);

    const int target = 90;
    const int step_delay = 12;

    int max_steps = 0;
    max_steps = std::max(max_steps, abs(target - current_lf));
    max_steps = std::max(max_steps, abs(target - current_rf));
    max_steps = std::max(max_steps, abs(target - current_lb));
    max_steps = std::max(max_steps, abs(target - current_rb));

    for (int step = 0; step <= max_steps; step++) {
        float progress = (max_steps > 0) ? (float)step / max_steps : 1.0f;

        int lf = current_lf + (int)((target - current_lf) * progress);
        int rf = current_rf + (int)((target - current_rf) * progress);
        int lb = current_lb + (int)((target - current_lb) * progress);
        int rb = current_rb + (int)((target - current_rb) * progress);

        ServoAngleSet(SERVO_LF, lf, 0);
        ServoAngleSet(SERVO_RF, rf, 0);
        ServoAngleSet(SERVO_LB, lb, 0);
        ServoAngleSet(SERVO_RB, rb, step_delay);
    }

    ServoInit(90, 90, 90, 90, 0, 90);
    is_otto_resting_ = true;
    vTaskDelay(pdMS_TO_TICKS(300));
    ESP_LOGI(TAG, "Dog standing up completed smoothly");
}

bool Otto::GetRestState() {
    return is_otto_resting_;
}

void Otto::SetRestState(bool state) {
    is_otto_resting_ = state;
}

void Otto::DogWalk(int steps, int speed_delay) {
    ESP_LOGI(TAG, "Dog walking forward for %d steps", steps);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(120));

    for (int i = 0; i < steps; i++) {
        ServoAngleSet(SERVO_LF, 35, 0);
        ServoAngleSet(SERVO_RB, 35, speed_delay);
        ServoAngleSet(SERVO_RF, 145, 0);
        ServoAngleSet(SERVO_LB, 145, speed_delay);

        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);

        ServoAngleSet(SERVO_RF, 35, 0);
        ServoAngleSet(SERVO_LB, 35, speed_delay);
        ServoAngleSet(SERVO_LF, 145, 0);
        ServoAngleSet(SERVO_RB, 145, speed_delay);

        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
    }

    ESP_LOGI(TAG, "Dog walk forward completed");
}

void Otto::DogWalkBack(int steps, int speed_delay) {
    ESP_LOGI(TAG, "Dog walking backward for %d steps", steps);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(120));

    for (int i = 0; i < steps; i++) {
        ServoAngleSet(SERVO_LF, 145, 0);
        ServoAngleSet(SERVO_RB, 145, speed_delay);
        ServoAngleSet(SERVO_RF, 35, 0);
        ServoAngleSet(SERVO_LB, 35, speed_delay);

        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);

        ServoAngleSet(SERVO_RF, 145, 0);
        ServoAngleSet(SERVO_LB, 145, speed_delay);
        ServoAngleSet(SERVO_LF, 35, 0);
        ServoAngleSet(SERVO_RB, 35, speed_delay);

        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
    }

    ESP_LOGI(TAG, "Dog walk backward completed");
}

void Otto::DogTurnLeft(int steps, int speed_delay) {
    ESP_LOGI(TAG, "Dog turning left for %d steps", steps);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(500));

    for (int i = 0; i < steps; i++) {
        ServoAngleSet(SERVO_RF, 45, 0);
        ServoAngleSet(SERVO_LB, 135, speed_delay);
        ServoAngleSet(SERVO_LF, 45, 0);
        ServoAngleSet(SERVO_RB, 135, speed_delay);

        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
    }

    ESP_LOGI(TAG, "Dog turn left completed");
}

void Otto::DogTurnRight(int steps, int speed_delay) {
    ESP_LOGI(TAG, "Dog turning right for %d steps", steps);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(500));

    for (int i = 0; i < steps; i++) {
        ServoAngleSet(SERVO_LF, 45, 0);
        ServoAngleSet(SERVO_RB, 135, speed_delay);
        ServoAngleSet(SERVO_RF, 45, 0);
        ServoAngleSet(SERVO_LB, 135, speed_delay);

        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);
    }

    ESP_LOGI(TAG, "Dog turn right completed");
}

void Otto::DogSitDown(int delay_time) {
    ESP_LOGI(TAG, "Dog sitting down smoothly");

    int current_lf = GetServoAngle(SERVO_LF);
    int current_rf = GetServoAngle(SERVO_RF);
    int current_lb = GetServoAngle(SERVO_LB);
    int current_rb = GetServoAngle(SERVO_RB);

    const int target_lf = 90;
    const int target_rf = 90;
    const int target_lb = 30;
    const int target_rb = 30;
    const int step_delay = 12;

    int max_steps = 0;
    max_steps = std::max(max_steps, abs(target_lf - current_lf));
    max_steps = std::max(max_steps, abs(target_rf - current_rf));
    max_steps = std::max(max_steps, abs(target_lb - current_lb));
    max_steps = std::max(max_steps, abs(target_rb - current_rb));

    for (int step = 0; step <= max_steps; step++) {
        float progress = (max_steps > 0) ? (float)step / max_steps : 1.0f;

        int lf = current_lf + (int)((target_lf - current_lf) * progress);
        int rf = current_rf + (int)((target_rf - current_rf) * progress);
        int lb = current_lb + (int)((target_lb - current_lb) * progress);
        int rb = current_rb + (int)((target_rb - current_rb) * progress);

        ServoAngleSet(SERVO_LF, lf, 0);
        ServoAngleSet(SERVO_RF, rf, 0);
        ServoAngleSet(SERVO_LB, lb, 0);
        ServoAngleSet(SERVO_RB, rb, step_delay);
    }

    ExecuteDogMovement(90, 90, 30, 30, 0);
    vTaskDelay(pdMS_TO_TICKS(delay_time));
    ESP_LOGI(TAG, "Dog sit down completed smoothly");
}

void Otto::DogLieDown(int delay_time) {
    ESP_LOGI(TAG, "Dog lying down completely");

    int current_lf = GetServoAngle(SERVO_LF);
    int current_rf = GetServoAngle(SERVO_RF);
    int current_lb = GetServoAngle(SERVO_LB);
    int current_rb = GetServoAngle(SERVO_RB);

    const int target = 5;
    const int step_delay = 12;

    int max_steps = 0;
    max_steps = std::max(max_steps, abs(target - current_lf));
    max_steps = std::max(max_steps, abs(target - current_rf));
    max_steps = std::max(max_steps, abs(target - current_lb));
    max_steps = std::max(max_steps, abs(target - current_rb));

    for (int step = 0; step <= max_steps; step++) {
        float progress = (max_steps > 0) ? (float)step / max_steps : 1.0f;

        int lf = current_lf + (int)((target - current_lf) * progress);
        int rf = current_rf + (int)((target - current_rf) * progress);
        int lb = current_lb + (int)((target - current_lb) * progress);
        int rb = current_rb + (int)((target - current_rb) * progress);

        ServoAngleSet(SERVO_LF, lf, 0);
        ServoAngleSet(SERVO_RF, rf, 0);
        ServoAngleSet(SERVO_LB, lb, 0);
        ServoAngleSet(SERVO_RB, rb, step_delay);
    }

    ExecuteDogMovement(5, 5, 5, 5, 0);
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_LOGI(TAG, "Dog lying down completed smoothly");
}

void Otto::DogJump(int delay_time) {
    ESP_LOGI(TAG, "Dog jumping");

    ExecuteDogMovement(60, 60, 60, 60, delay_time);
    ExecuteDogMovement(120, 120, 120, 120, 100);

    vTaskDelay(pdMS_TO_TICKS(300));
    StandUp();

    ESP_LOGI(TAG, "Dog jump completed");
}

void Otto::DogBow(int delay_time) {
    ESP_LOGI(TAG, "Dog bowing smoothly");

    int current_lf = GetServoAngle(SERVO_LF);
    int current_rf = GetServoAngle(SERVO_RF);
    int current_lb = GetServoAngle(SERVO_LB);
    int current_rb = GetServoAngle(SERVO_RB);

    const int target_lf = 0;
    const int target_rf = 0;
    const int target_lb = 90;
    const int target_rb = 90;
    const int step_delay = 12;

    int max_steps = 0;
    max_steps = std::max(max_steps, abs(target_lf - current_lf));
    max_steps = std::max(max_steps, abs(target_rf - current_rf));
    max_steps = std::max(max_steps, abs(target_lb - current_lb));
    max_steps = std::max(max_steps, abs(target_rb - current_rb));

    for (int step = 0; step <= max_steps; step++) {
        float progress = (max_steps > 0) ? (float)step / max_steps : 1.0f;

        int lf = current_lf + (int)((target_lf - current_lf) * progress);
        int rf = current_rf + (int)((target_rf - current_rf) * progress);
        int lb = current_lb + (int)((target_lb - current_lb) * progress);
        int rb = current_rb + (int)((target_rb - current_rb) * progress);

        ServoAngleSet(SERVO_LF, lf, 0);
        ServoAngleSet(SERVO_RF, rf, 0);
        ServoAngleSet(SERVO_LB, lb, 0);
        ServoAngleSet(SERVO_RB, rb, step_delay);
    }

    ExecuteDogMovement(0, 0, 90, 90, 0);
    vTaskDelay(pdMS_TO_TICKS(delay_time));
    StandUp();

    ESP_LOGI(TAG, "Dog bow completed smoothly");
}

void Otto::DogDance(int cycles, int speed_delay) {
    ESP_LOGI(TAG, "Dog dancing for %d cycles", cycles);

    for (int i = 0; i < cycles; i++) {
        ExecuteDogMovement(60, 120, 60, 120, 200);
        ExecuteDogMovement(120, 60, 120, 60, 200);
        ExecuteDogMovement(75, 75, 105, 105, 150);
        vTaskDelay(pdMS_TO_TICKS(100));
        ExecuteDogMovement(105, 105, 75, 75, 150);
    }

    StandUp();
    ESP_LOGI(TAG, "Dog dance completed");
}

void Otto::DogWaveRightFoot(int waves, int speed_delay) {
    ESP_LOGI(TAG, "Dog waving right front foot %d times (sitting)", waves);

    ExecuteDogMovement(90, 90, 30, 30, 300);

    for (int wave_count = 0; wave_count < waves; wave_count++) {
        for (int angle = 90; angle >= 0; angle -= 5) {
            ServoAngleSet(SERVO_RF, angle, 0);
            vTaskDelay(pdMS_TO_TICKS(16));
        }

        vTaskDelay(pdMS_TO_TICKS(speed_delay));

        for (int angle = 0; angle <= 90; angle += 5) {
            ServoAngleSet(SERVO_RF, angle, 0);
            vTaskDelay(pdMS_TO_TICKS(16));
        }

        vTaskDelay(pdMS_TO_TICKS(speed_delay));
    }

    ESP_LOGI(TAG, "Right foot wave completed (sitting)");
    DogSitDown(300);
}

void Otto::DogDance4Feet(int cycles, int speed_delay) {
    ESP_LOGI(TAG, "Dog dancing with 4 feet for %d cycles", cycles);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(200));

    for (int cycle = 0; cycle < cycles; cycle++) {
        ESP_LOGI(TAG, "All feet forward");
        ExecuteDogMovement(60, 60, 60, 60, speed_delay);
        vTaskDelay(pdMS_TO_TICKS(400));

        ESP_LOGI(TAG, "All feet backward");
        ExecuteDogMovement(120, 120, 120, 120, speed_delay);
        vTaskDelay(pdMS_TO_TICKS(400));

        ExecuteDogMovement(90, 90, 90, 90, speed_delay);
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(500));

    ESP_LOGI(TAG, "4-feet dance completed");
}

void Otto::DogSwing(int cycles, int speed_delay) {
    ESP_LOGI(TAG, "Dog swinging for %d cycles", cycles);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(500));

    for (int i = 90; i > 30; i--) {
        ExecuteDogMovement(i, i, i, i, 0);
        vTaskDelay(pdMS_TO_TICKS(speed_delay));
    }

    for (int temp = 0; temp < cycles; temp++) {
        for (int i = 30; i < 90; i++) {
            ExecuteDogMovement(i, 110 - i, i, 110 - i, 0);
            vTaskDelay(pdMS_TO_TICKS(speed_delay));
        }
        for (int i = 90; i > 30; i--) {
            ExecuteDogMovement(i, 110 - i, i, 110 - i, 0);
            vTaskDelay(pdMS_TO_TICKS(speed_delay));
        }
    }

    DogSitDown(0);
    ESP_LOGI(TAG, "Dog swing completed");
}

void Otto::DogStretch(int cycles, int speed_delay) {
    ESP_LOGI(TAG, "Dog stretching for %d cycles", cycles);

    ExecuteDogMovement(90, 90, 90, 90, 80);

    for (int i = 0; i < cycles; i++) {
        for (int j = 90; j > 10; j--) {
            ExecuteDogMovement(j, j, 90, 90, speed_delay);
        }
        for (int j = 10; j < 90; j++) {
            ExecuteDogMovement(j, j, 90, 90, speed_delay);
        }

        for (int j = 90; j < 170; j++) {
            ExecuteDogMovement(90, 90, j, j, speed_delay);
        }
        for (int j = 170; j > 90; j--) {
            ExecuteDogMovement(90, 90, j, j, speed_delay);
        }
    }

    ESP_LOGI(TAG, "Dog stretch completed");
}

void Otto::DogScratch(int scratches, int speed_delay) {
    ESP_LOGI(TAG, "Dog scratching %d times", scratches);

    DogSitDown(500);
    vTaskDelay(pdMS_TO_TICKS(300));

    for (int scratch_count = 0; scratch_count < scratches; scratch_count++) {
        for (int angle = 30; angle >= 0; angle -= 10) {
            ServoAngleSet(SERVO_RB, angle, 0);
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        vTaskDelay(pdMS_TO_TICKS(speed_delay));

        for (int angle = 0; angle <= 30; angle += 10) {
            ServoAngleSet(SERVO_RB, angle, 0);
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        vTaskDelay(pdMS_TO_TICKS(speed_delay));
    }

    ESP_LOGI(TAG, "Dog scratch completed");
}

void Otto::WagTail(int wags, int speed_delay) {
    if (servo_pins_[SERVO_TAIL] == -1) {
        ESP_LOGW(TAG, "Tail servo not connected, skipping wag tail");
        return;
    }

    ESP_LOGI(TAG, "Wagging tail %d times", wags);

    const int tail_center = 90;
    const int tail_left = 30;
    const int tail_right = 150;

    ServoAngleSet(SERVO_TAIL, tail_center, 0);
    vTaskDelay(pdMS_TO_TICKS(200));

    for (int wag_count = 0; wag_count < wags; wag_count++) {
        ServoAngleSet(SERVO_TAIL, tail_right, 0);
        vTaskDelay(pdMS_TO_TICKS(speed_delay));

        ServoAngleSet(SERVO_TAIL, tail_left, 0);
        vTaskDelay(pdMS_TO_TICKS(speed_delay));
    }

    ServoAngleSet(SERVO_TAIL, tail_center, 0);
    ESP_LOGI(TAG, "Tail wag completed");
}

void Otto::DogRollOver(int rolls, int speed_delay) {
    ESP_LOGI(TAG, "Rolling over %d times", rolls);

    DogLieDown(800);
    vTaskDelay(pdMS_TO_TICKS(500));

    for (int roll_count = 0; roll_count < rolls; roll_count++) {
        ExecuteDogMovement(150, 30, 150, 30, speed_delay);
        vTaskDelay(pdMS_TO_TICKS(speed_delay * 2));

        ExecuteDogMovement(90, 90, 90, 90, speed_delay);
        vTaskDelay(pdMS_TO_TICKS(speed_delay));

        ExecuteDogMovement(30, 150, 30, 150, speed_delay);
        vTaskDelay(pdMS_TO_TICKS(speed_delay * 2));

        ExecuteDogMovement(90, 90, 90, 90, speed_delay);
        vTaskDelay(pdMS_TO_TICKS(speed_delay));
    }

    StandUp();
    ESP_LOGI(TAG, "Roll over completed");
}

void Otto::DogPlayDead(int duration_seconds) {
    ESP_LOGI(TAG, "Playing dead for %d seconds", duration_seconds);

    DogLieDown(1200);
    vTaskDelay(pdMS_TO_TICKS(500));

    int total_delay = duration_seconds * 1000;
    int check_interval = 1000;
    int checks = total_delay / check_interval;

    for (int i = 0; i < checks; i++) {
        ESP_LOGI(TAG, "Still playing dead... (%d/%d seconds)", i + 1, duration_seconds);
        vTaskDelay(pdMS_TO_TICKS(check_interval));
    }

    ESP_LOGI(TAG, "Coming back to life...");
    StandUp();

    ESP_LOGI(TAG, "Play dead completed");
}

void Otto::DogShakePaw(int shakes, int speed_delay) {
    ESP_LOGI(TAG, "Shaking paw %d times", shakes);

    Home();
    vTaskDelay(pdMS_TO_TICKS(50));

    for (int i = 0; i < shakes; i++) {
        ExecuteDogMovement(80, 75, 70, 110, speed_delay / 2);
        vTaskDelay(pdMS_TO_TICKS(40));

        ExecuteDogMovement(80, 0, 70, 110, speed_delay / 4);
        vTaskDelay(pdMS_TO_TICKS(150));

        ExecuteDogMovement(80, 90, 70, 110, speed_delay / 4);
        vTaskDelay(pdMS_TO_TICKS(40));
    }

    Home();
    ESP_LOGI(TAG, "Shake paw completed");
}

void Otto::DogSidestep(int steps, int speed_delay, int direction) {
    ESP_LOGI(TAG, "Sidestepping %d steps, direction=%d", steps, direction);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(200));

    for (int i = 0; i < steps; i++) {
        if (direction > 0) {
            ExecuteDogMovement(120, 80, 120, 80, speed_delay);
            vTaskDelay(pdMS_TO_TICKS(speed_delay));

            ExecuteDogMovement(80, 120, 80, 120, speed_delay);
            vTaskDelay(pdMS_TO_TICKS(speed_delay));
        } else {
            ExecuteDogMovement(80, 120, 80, 120, speed_delay);
            vTaskDelay(pdMS_TO_TICKS(speed_delay));

            ExecuteDogMovement(120, 80, 120, 80, speed_delay);
            vTaskDelay(pdMS_TO_TICKS(speed_delay));
        }
    }

    Home();
    ESP_LOGI(TAG, "Sidestep completed");
}

void Otto::DogPushup(int pushups, int speed_delay) {
    ESP_LOGI(TAG, "Doing %d pushups", pushups);

    DogLieDown(speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(500));

    for (int i = 0; i < pushups; i++) {
        ExecuteDogMovement(35, 35, 95, 95, speed_delay * 2);
        vTaskDelay(pdMS_TO_TICKS(500));

        ExecuteDogMovement(100, 100, 95, 95, speed_delay * 2);
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    StandUp();
    ESP_LOGI(TAG, "Pushup completed");
}

void Otto::DogToilet(int hold_ms, int speed_delay) {
    ESP_LOGI(TAG, "Starting toilet squat pose, hold %d ms", hold_ms);

    DogSitDown(speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(400));

    ExecuteDogMovement(100, 100, 130, 130, speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(300));

    WagTail(2, 120);

    vTaskDelay(pdMS_TO_TICKS(hold_ms));

    DogSitDown(speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(300));
    Home();
    ESP_LOGI(TAG, "Toilet pose complete");
}

void Otto::DogBalance(int duration_ms, int speed_delay) {
    ESP_LOGI(TAG, "Balancing on hind legs for %d ms", duration_ms);

    auto display = Board::GetInstance().GetDisplay();
    if (display) {
        display->SetEmotion("neutral");
    }

    ExecuteDogMovement(70, 70, 60, 60, speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(500));

    ExecuteDogMovement(100, 100, 50, 50, speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(300));

    ExecuteDogMovement(120, 120, 45, 45, speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(300));

    ExecuteDogMovement(140, 140, 40, 40, speed_delay * 2);

    vTaskDelay(pdMS_TO_TICKS(duration_ms));

    ExecuteDogMovement(110, 110, 50, 50, speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(300));

    ExecuteDogMovement(90, 90, 75, 75, speed_delay * 2);
    vTaskDelay(pdMS_TO_TICKS(300));

    Home();
    ESP_LOGI(TAG, "Balance completed");
}

void Otto::Jump(float steps, int period) {
    ESP_LOGI(TAG, "Legacy jump function");
    DogJump(period / 2);
}

void Otto::Walk(float steps, int period, int dir) {
    ESP_LOGI(TAG, "Legacy walk function");
    int step_count = (int)steps;
    int speed_delay = period / 4;

    if (dir == FORWARD) {
        DogWalk(step_count, speed_delay);
    } else {
        DogWalkBack(step_count, speed_delay);
    }
}

void Otto::Turn(float steps, int period, int dir) {
    ESP_LOGI(TAG, "Legacy turn function");
    int step_count = (int)steps;
    int speed_delay = period / 4;

    if (dir == LEFT) {
        DogTurnLeft(step_count, speed_delay);
    } else {
        DogTurnRight(step_count, speed_delay);
    }
}

void Otto::Bend(int steps, int period, int dir) {
    ESP_LOGI(TAG, "Legacy bend function");
    DogBow(period);
}

void Otto::EnableServoLimit(int diff_limit) {
    for (int i = 0; i < SERVO_COUNT; i++) {
        if (servo_pins_[i] != -1) {
            servo_[i].SetLimiter(diff_limit);
        }
    }
}

void Otto::DisableServoLimit() {
    for (int i = 0; i < SERVO_COUNT; i++) {
        if (servo_pins_[i] != -1) {
            servo_[i].DisableLimiter();
        }
    }
}

void Otto::Stop() {
    ESP_LOGI(TAG, "Stop requested - FORCE CANCEL all movements");

    xEventGroupSetBits(action_event_group_, STOP_ACTION_BIT);

    servo_[SERVO_LF].Stop();
    servo_[SERVO_LF].Reset();
    servo_[SERVO_RF].Stop();
    servo_[SERVO_RF].Reset();
    servo_[SERVO_LB].Stop();
    servo_[SERVO_LB].Reset();
    servo_[SERVO_RB].Stop();
    servo_[SERVO_RB].Reset();
    servo_[SERVO_TAIL].Stop();
    servo_[SERVO_TAIL].Reset();

    vTaskDelay(pdMS_TO_TICKS(50));

    servo_[SERVO_LF].SetPosition(90);
    servo_[SERVO_RF].SetPosition(90);
    servo_[SERVO_LB].SetPosition(90);
    servo_[SERVO_RB].SetPosition(90);

    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_LOGI(TAG, "All movements FORCEFULLY stopped");
}

bool Otto::IsActionStopped() {
    EventBits_t bits = xEventGroupGetBits(action_event_group_);
    return (bits & STOP_ACTION_BIT) != 0;
}

void Otto::ContinuousWalk(int speed_delay) {
    ESP_LOGI(TAG, "Starting continuous walk forward");

    xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(120));

    while (true) {
        if (IsActionStopped()) {
            ESP_LOGI(TAG, "Continuous walk stopped");
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_LF, 35, 0);
        ServoAngleSet(SERVO_RB, 35, speed_delay);
        ServoAngleSet(SERVO_RF, 145, 0);
        ServoAngleSet(SERVO_LB, 145, speed_delay);

        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);

        if (IsActionStopped()) {
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_RF, 35, 0);
        ServoAngleSet(SERVO_LB, 35, speed_delay);
        ServoAngleSet(SERVO_LF, 145, 0);
        ServoAngleSet(SERVO_RB, 145, speed_delay);

        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
    }

    StandUp();
    ESP_LOGI(TAG, "Continuous walk completed");
}

void Otto::ContinuousWalkBack(int speed_delay) {
    ESP_LOGI(TAG, "Starting continuous walk backward");

    xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(120));

    while (true) {
        if (IsActionStopped()) {
            ESP_LOGI(TAG, "Continuous walk back stopped");
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_LF, 145, 0);
        ServoAngleSet(SERVO_RB, 145, speed_delay);
        ServoAngleSet(SERVO_RF, 35, 0);
        ServoAngleSet(SERVO_LB, 35, speed_delay);

        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);

        if (IsActionStopped()) {
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_RF, 145, 0);
        ServoAngleSet(SERVO_LB, 145, speed_delay);
        ServoAngleSet(SERVO_LF, 35, 0);
        ServoAngleSet(SERVO_RB, 35, speed_delay);

        ServoAngleSet(SERVO_RF, 90, 0);
        ServoAngleSet(SERVO_LB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, 0);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
    }

    StandUp();
    ESP_LOGI(TAG, "Continuous walk back completed");
}

void Otto::ContinuousTurnLeft(int speed_delay) {
    ESP_LOGI(TAG, "Starting continuous turn left");

    xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(200));

    while (true) {
        if (IsActionStopped()) {
            ESP_LOGI(TAG, "Continuous turn left stopped");
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_RF, 90, speed_delay);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, speed_delay);
        ServoAngleSet(SERVO_LB, 90, speed_delay);

        ServoAngleSet(SERVO_RF, 90, speed_delay);
        ServoAngleSet(SERVO_RB, 50, speed_delay);
        ServoAngleSet(SERVO_LF, 130, speed_delay);
        ServoAngleSet(SERVO_LB, 90, speed_delay);

        if (IsActionStopped()) {
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_RF, 130, speed_delay);
        ServoAngleSet(SERVO_RB, 50, speed_delay);
        ServoAngleSet(SERVO_LF, 130, speed_delay);
        ServoAngleSet(SERVO_LB, 50, speed_delay);

        ServoAngleSet(SERVO_RF, 130, speed_delay);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, speed_delay);
        ServoAngleSet(SERVO_LB, 50, speed_delay);
    }

    StandUp();
    ESP_LOGI(TAG, "Continuous turn left completed");
}

void Otto::ContinuousTurnRight(int speed_delay) {
    ESP_LOGI(TAG, "Starting continuous turn right");

    xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);

    StandUp();
    vTaskDelay(pdMS_TO_TICKS(200));

    while (true) {
        if (IsActionStopped()) {
            ESP_LOGI(TAG, "Continuous turn right stopped");
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_RF, 130, speed_delay);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, speed_delay);
        ServoAngleSet(SERVO_LB, 50, speed_delay);

        ServoAngleSet(SERVO_RF, 130, speed_delay);
        ServoAngleSet(SERVO_RB, 50, speed_delay);
        ServoAngleSet(SERVO_LF, 130, speed_delay);
        ServoAngleSet(SERVO_LB, 50, speed_delay);

        if (IsActionStopped()) {
            xEventGroupClearBits(action_event_group_, STOP_ACTION_BIT);
            break;
        }

        ServoAngleSet(SERVO_RF, 90, speed_delay);
        ServoAngleSet(SERVO_RB, 50, speed_delay);
        ServoAngleSet(SERVO_LF, 130, speed_delay);
        ServoAngleSet(SERVO_LB, 90, speed_delay);

        ServoAngleSet(SERVO_RF, 90, speed_delay);
        ServoAngleSet(SERVO_RB, 90, speed_delay);
        ServoAngleSet(SERVO_LF, 90, speed_delay);
        ServoAngleSet(SERVO_LB, 90, speed_delay);
    }

    StandUp();
    ESP_LOGI(TAG, "Continuous turn right completed");
}

void Otto::SetIdleCallback(std::function<void()> callback) {
    idle_callback_ = callback;
}

void Otto::TriggerRandomIdleAction() {
    ESP_LOGI(TAG, "Triggering random idle action");

    int rand_action = rand() % 4;

    switch (rand_action) {
        case 0:
            DogStretch(1, 15);
            break;
        case 1:
            DogScratch(3, 50);
            break;
        case 2:
            WagTail(3, 100);
            break;
        case 3:
            DogBow(1500);
            break;
    }

    vTaskDelay(pdMS_TO_TICKS(2000));
    DogLieDown(1000);

    if (idle_callback_) {
        idle_callback_();
    }

    ESP_LOGI(TAG, "Idle action completed");
}

void Otto::IdleTaskWrapper(void* arg) {
    Otto* otto = static_cast<Otto*>(arg);
    otto->IdleTask();
    otto->idle_task_handle_ = nullptr;
    vTaskDeleteWithCaps(nullptr);
}

void Otto::IdleTask() {
    ESP_LOGI(TAG, "Idle task started");

    int rand_time = 0;

    while (idle_task_running_) {
        rand_time = (rand() % 121) + 60;
        ESP_LOGI(TAG, "Next idle action in %d seconds", rand_time);

        while (rand_time > 0 && idle_task_running_) {
            vTaskDelay(pdMS_TO_TICKS(1000));

            if (!is_otto_resting_) {
                ESP_LOGI(TAG, "Device active, resetting idle timer");
                rand_time = 0;
                break;
            }

            rand_time--;

            if (rand_time == 0 && is_otto_resting_) {
                TriggerRandomIdleAction();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    ESP_LOGI(TAG, "Idle task stopped");
}

void Otto::StartIdleTask() {
    if (idle_task_handle_ != nullptr) {
        ESP_LOGW(TAG, "Idle task already running");
        return;
    }

    ESP_LOGI(TAG, "Starting idle monitoring task");
    idle_task_running_ = true;

    xTaskCreateWithCaps(
        IdleTaskWrapper,
        "otto_idle_task",
        2048,
        this,
        1,
        &idle_task_handle_,
        MALLOC_CAP_SPIRAM
    );
}
