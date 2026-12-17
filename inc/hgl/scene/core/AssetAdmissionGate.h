#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * AssetAdmissionGate - 资源树的「准入 / GPU 退休」闸门（方案 A §4.4 / §4.6，批次 R2-C）
 *
 * 解决的问题：
 *
 * 1. **准入不关**：关闭流程已经开始，但 `GetOrLoad` / `CreateTexture2DAsync` /
 *    `BeginRecipeDirectory` 这类入口仍在接受新工作，于是「生产者是否已停」永远无法
 *    被证明（D1）。闸门把这件事变成一个可查询、可拒绝的事实。
 *
 * 2. **析构代替退休**（D2）：注册表/资产作为值成员随宿主析构，析构里直接
 *    `delete` 持有 GPU 依赖对象的元素。若此时设备已不再可用，那就是「用析构赌运气」。
 *    闸门提供 `IsGPURetireOpen()`：为假时退休动作必须被**拒绝并记账**，
 *    指针原样保留（O1 = `leak_and_report`），由报告说明泄漏，而不是静默销毁。
 *
 * 设计约束：
 * - 本头文件不依赖任何 Vulkan 类型，可被 ECS / 资产层 / 测试直接 include。
 * - 闸位与计数器全部是 `hgl::atom<>`（修1.2）：翻转仍只在主线程（与 `Close()` 同一
 *   线程约束），但其他线程的读取与计数递增不再是数据竞争 —— 流送线程的延迟提交、
 *   引用归零触发的卸载都可能与关闸并发，普通 `bool` / `uint32_t` 在那儿是 UB。
 *   原子性只保证「不撕裂、可见」，**不提供时序**：本闸门仍是尽力拒绝，
 *   读取到的开/关只是瞬间快照，真正的顺序仍由主线程的关闭序列负责。
 * - 每一次拒绝都必须**可判定**（返回 nullptr / false / <0），并计数 + 告警一次，
 *   不允许静默吞掉。
 */

#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/sync/Atomic.h>
#include <hgl/type/String.h>

namespace hgl::scene{

/**
 * 混入式闸门：由各资源树（注册表 / 异步加载通道 / 纹理管理器）持有。
 *
 * 之所以做成「混入 + 由上层下推」而不是让每个子对象去查 `GraphicsContext`：
 * 多数注册表是值成员、没有上下文反向指针；下推一个布尔位既不引入新的耦合，
 * 也让子对象在独立使用（工具 / 示例 / 单测）时行为不变。
 */
class AssetAdmissionGate
{
public:

    /// 是否还接受新的准入（新建 / 加载 / 提交异步工作）。
    bool AreAdmissionsOpen() const { return admissions_open_.load(); }

    /// 是否还允许释放 GPU 依赖对象（false = 设备状态未证明可安全退休）。
    bool IsGPURetireOpen() const { return gpu_retire_open_.load(); }

    /// 累计被拒绝的入口调用次数（写进关闭报告，供审计）。
    uint32_t GetRefusedAdmissionCount() const { return refused_admissions_.load(); }

    /**
     * 关闭准入（幂等）。
     *
     * @param gpu_retire_open 设备证据是否支持在此之后释放 GPU 依赖对象。
     *        关闭流程里通常先以 false 关闸，待静默点通过后再由退休阶段置回 true；
     *        设备丢失/已销毁时保持 false，于是所有退休点自动变为「保活 + 记账」。
     */
    void CloseAdmissions(bool gpu_retire_open)
    {
        if(!admissions_open_.load() && gpu_retire_open_.load()==gpu_retire_open)
            return;

        admissions_open_  = false;
        gpu_retire_open_  = gpu_retire_open;
    }

    /// 仅更新退休位（准入已关时使用；不反向打开准入）。
    void SetGPURetireOpen(bool open) { gpu_retire_open_.store(open); }

    /// 准入检查：`if(!tree->AdmissionsAllowed("...")) return nullptr;`
    bool AdmissionsAllowed(const char *what)
    {
        if(admissions_open_.load())
            return true;

        Refuse(what);
        return false;
    }

    /// 显式记一次准入拒绝：返回值无法表达失败、或需要自定义处置的入口用这个。
    bool RefuseAdmission(const char *what) { return Refuse(what); }

    /// 退休检查：为假时调用方必须保留指针并记账，不得销毁。
    /// 计数只进「退休拒绝」桶（不污染准入计数），告警只发一次 —— 退休检查点
    /// 可能被逐帧重访（引用归零 / 重复 Clear），刷屏会埋掉真正的关闭日志。
    bool RetireAllowed(const char *what)
    {
        if(gpu_retire_open_.load())
            return true;

        ++refused_retirements_;
        RefuseOnce(what);
        return false;
    }

    uint32_t GetRefusedRetirementCount() const { return refused_retirements_.load(); }

    /**
     * 退休拒绝的「记账但不刷屏」版本：计数器照常增加，告警只在首次发出。
     *
     * 用于可能被逐帧重复调用的入口（如引用归零触发的 payload 卸载）——
     * 这些点必须保留对象，但每次重访都打一行会把关闭日志埋掉。
     */
    void NoteRetireRefusal(const char *what)
    {
        ++refused_retirements_;
        RefuseOnce(what);
    }

protected:

    /// 统一拒绝出口：计数 + 告警，返回 false 便于直接串到调用点。
    bool Refuse(const char *what)
    {
        const uint32_t total = static_cast<uint32_t>(++refused_admissions_);

        MLogWarning(ECSCore, u8"[CLOSE] 准入/退休已关，拒绝 %s（累计拒绝 %u 次）",
                    what?what:"(null)",total);
        return false;
    }

    /// 同 Refuse()，但同一闸门只告警一次（计数照常累计）。
    /// exchange 保证并发下也只有一个线程真正发出这一行。
    void RefuseOnce(const char *what)
    {
        if(refusal_logged_.exchange(true))
            return;

        MLogWarning(ECSCore, u8"[CLOSE] 退休已关，拒绝并保留 %s（计数继续累计）",what?what:"(null)");
    }

protected:

    hgl::atom_bool    admissions_open_     {true};
    hgl::atom_bool    gpu_retire_open_     {true};
    hgl::atom_bool    refusal_logged_      {false};
    hgl::atom_uint32  refused_admissions_  {0};
    hgl::atom_uint32  refused_retirements_ {0};
};

}//namespace hgl::scene
