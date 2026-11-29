/*
 * motion/Motor.h —— 电机输出层（TB6612FNG ×2，左右分侧）
 *
 * 引脚以 Motor.cpp 里那 8 个常量为准（本注释与它逐脚一致，2026-11-28 校正）：
 *   左轮：PWM = GPIO4，IN1 = GPIO5，IN2 = GPIO6，STBY = GPIO7
 *   右轮：PWM = GPIO1，IN1 = GPIO2，IN2 = GPIO42，STBY = GPIO41
 * 对应《05-接线文档.md》§2.4/§2.5 的丝印顺序 PWMA→AIN2→AIN1→STBY：
 *   #1 左片 PWMA=4 / AIN2=6 / AIN1=5 / STBY=7；#2 右片 PWMA=1 / AIN2=42 / AIN1=2 / STBY=41。
 *   IN1 永远接 AIN1、IN2 永远接 AIN2，**不要按排针的物理先后顺序接线**。
 *
 * ⚠️ 历史陷阱（2026-11-28 之前的口径，已作废，别照这个接线）：
 *   左轮曾用 1/42/2/41、右轮曾用 40/38/39/47。现在 GPIO38 是测速输入（PCNT，INPUT_PULLUP 会抢脚）、
 *   39/40 是超声波、47/48 是舵机 —— 照旧表接线会导致「其中一侧完全不动」。
 *
 * 【临时换脚】8 个脚都可在 Motor.cpp 顶部用宏覆盖，只改一处即可验证「是不是这个脚坏了」：
 *   -DMOTOR_RIGHT_IN1_PIN=21 （把右轮 IN1 从 GPIO2 换到全板唯一空闲脚 GPIO21）
 * 可行替换（2026-11-28 占用表之外的空闲脚）：**GPIO21**；其次 GPIO47/48（会牺牲舵机 B/A）。
 *
 * 其中 GPIO39~42 复用为 JTAG：占用后只失去**外接 JTAG 探针**；ESP32-S3 内置 USB-JTAG
 * 也不可用（GPIO19/20 已让给板间 UART1），调试看 UART0（GPIO43/44）串口日志。
 *
 * 分工：
 *   MotionControl 只算目标（轮速 / PWM 百分比），本类只负责把百分比写进硬件；
 *   不做任何差速运算、不参与 120 ms 动作自停判定（自停由 MotionManager 负责）。
 *
 * 上电安全：
 *   begin() 先把两路 PWM 占空比设为 0、方向脚拉低、STBY 拉低（TB6612 整板休眠、输出高阻），
 *   初始化完成后才允许 setPercent() 写电平；stop() 同时把 PWM 与 STBY 归零。
 *
 * 可关：
 *   编译期开关 MOTOR_OUTPUT_ENABLE（默认 1）。不接电机做桌面调试时，
 *   在 platformio.ini 的 build_flags 里加 -DMOTOR_OUTPUT_ENABLE=0，本类全部退化为空操作。
 *
 * 单驱动：
 *   编译期开关 MOTOR_SINGLE_LEFT（默认 0 = 双侧正式配置）。只接了左侧 TB6612（#1）、
 *   右侧那组还没接时置 1：右侧四个引脚完全不配置、不写电平，也不参与 begin() 的
 *   就绪判定与任何告警，左侧前进/后退/转向照常工作。
 */
#ifndef MAIN_MOTION_MOTOR_H
#define MAIN_MOTION_MOTOR_H

#include <Arduino.h>

#ifndef MOTOR_OUTPUT_ENABLE
#define MOTOR_OUTPUT_ENABLE 1
#endif

#ifndef MOTOR_SINGLE_LEFT
#define MOTOR_SINGLE_LEFT 0
#endif

// ==================== 按侧方向取反（2026-11-27 引入，2026-11-28 实车定值）====================
// 两侧电机镜像安装时，同一套 IN1/IN2 电平会让某一侧物理反转。这里在输出层取反：
// 等价于同时交换该侧的 IN1/IN2，PWM 幅值不变（不是把线拆了重接）。
//
// 2026-11-28 实车后退测试结论（当前取值的依据，勿再凭猜测改回 0）：
//   后退命令下发 L=-100 / R=-100（右侧实写 IN1=0、IN2=1）时，**右侧两个轮子实际是向前转的**，
//   即右侧整侧极性反了；取反后右侧写 IN1=1、IN2=0 → 与左侧同向后退。
//   所以 `MOTOR_RIGHT_INVERT=1` 是实测值，不是猜测；左侧实测正确，保持 0。
// 只影响物理转向，不影响 MotionControl 里的逻辑轮速与上报符号。
// 判据（何时该改）：台架自检 MOTOR_SELFTEST_ENABLE=1 单侧点动时，
//   若某一侧「前进命令向后转」，就把对应侧改成 1；两侧同向即正确。
#ifndef MOTOR_LEFT_INVERT
#define MOTOR_LEFT_INVERT 0
#endif
#ifndef MOTOR_RIGHT_INVERT
#define MOTOR_RIGHT_INVERT 1
#endif

class Motor {
  public:
    // 初始化引脚与 LEDC：完成前不会有任何输出。失败返回 false（不阻塞其它模块）。
    static bool begin();
    // 百分比输出：-100~+100，正数 = 车头方向；0 = 停（PWM 0、方向低、STBY 低）。
    static void setPercent(int leftPercent, int rightPercent);
    // 立即停止：PWM=0、方向脚低、STBY 低。
    static void stop();
    static bool ready();
    // 台架自检取证：打印 8 条信号脚的**真实电平**与两路 PWM 占空比（读回引脚，不是打印变量）。
    // 用来一眼区分「代码没写」「写了但被别的模块抢回去」「写了但线没接」三种情况。
    static void dumpPins(const char* tag);
    // 同上，但写成紧凑字符串（能塞进一条 LOG 帧推给 App）：PINS L4=1023/5:0/6:1/7:1 R...
    // 返回写入的字符数。
    static size_t formatPins(char* buf, size_t len);

  private:
    static void writeSide(uint8_t pwmPin, uint8_t in1Pin, uint8_t in2Pin, int percent);
};

#endif  // MAIN_MOTION_MOTOR_H
