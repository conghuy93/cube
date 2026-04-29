/*
    Otto Robot Controller Header
*/

#ifndef OTTO_CONTROLLER_H
#define OTTO_CONTROLLER_H

#include <cstdint>
#include <string>

class OttoController {
public:
    OttoController();
    ~OttoController();

    void ExecuteAction(int action_type, int steps, int speed, int direction, int amount);
    void StopAll();
    void SetServoAngle(int servo_id, int angle);
    int GetServoAngle(int servo_id);
    void ApplyServoHome(int lf, int rf, int lb, int rb);
    void SetIdleTimeout(int64_t timeout_ms);
    void SetChargingMode(bool charging);

    void RegisterMcpTools();

private:
    void QueueAction(int action_type, int steps, int speed, int direction, int amount);
    void LoadTrimsFromNVS();
    void LoadServoHomeFromNVS();
    void LoadIdleTimeoutFromNVS();

    // Internal state
    void* action_queue_;
    void* action_task_handle_;
    bool is_action_in_progress_;
    int64_t idle_timeout_ms_;
    bool idle_mode_;
    bool is_charging_mode_;
};

// Initialize the global Otto controller
void InitializeOttoController();

#endif // OTTO_CONTROLLER_H
