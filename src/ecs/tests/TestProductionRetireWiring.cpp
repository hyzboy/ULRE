/**
 * TestProductionRetireWiring —— rh7-production-retire-wiring：把「零生产调用者」
 * 的带凭据退休入口真正接到生产路径上。
 *
 * ── 接线前的缺口 ────────────────────────────────────────────────────────────
 *
 * `RetireIBO / RetireVertexAttribBuffer / RetireDeviceBuffer / RetireComputePipeline /
 * RetireTextureAsset` 与四个资产侧泵此前只有转发和测试在调；生产侧走的是
 * **无凭据**的 `ReleaseXXX`，它们在「设备未证明静默」时只能拒绝（fail-closed），
 * 拒绝之后没有任何人再管那个句柄 —— 要么永久泄漏，要么被调用方当成已释放。
 *
 * ── 接线形状 ────────────────────────────────────────────────────────────────
 *
 *   生产端（拒绝分支内）           派发端（真实提交成功后的帧边界）
 *   ReleaseXXX 拒绝 ──park──▶ CredentialRetireBook ──token──▶ RetireXXX
 *                                  （只存句柄）        │
 *                                                      ▼
 *                                              PumpAssetRetirement
 *
 * 凭据唯一来源是 `IRenderTarget::GetLastQueueSubmission()` —— 提交成功瞬间保存、
 * 之后原样读取的不可变 token；簿里**绝不存 token**，也绝不在事后重新组装。
 *
 * ── 两类断言 ────────────────────────────────────────────────────────────────
 *
 * PW-1 是**真实行为**：CredentialRetireBook 是纯 CPU 容器，可直接实例化验证
 *      幂等 park / 容量上限 / 保序摘除 / 倒序派发遍历的安全性。
 * PW-2..PW-6 是**源码契约**：接线横跨 Vulkan 设备、上传队列与帧事务，
 *      `src/ecs/tests` 下没有图形设备（同 TestProductionTokenContract 的限制），
 *      但「拒绝分支是否 park」「派发是否只在有效凭据下发生」「泵是否有驱动者」
 *      在源码层面可判定。任何一处被改回「拒绝后无人接管」「无凭据也派发」
 *      「泵没有生产驱动者」，本测试立刻失败。
 *
 * 注意：所有源码匹配串必须是纯 ASCII —— 源文件里的中文注释与 MSVC 代码页相关，
 * 拿它当 needle 会随编码环境漂移。
 */

#include <hgl/ecs/support/line/LineBufferCommon.h>
#include <hgl/scene/core/CredentialRetireBook.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestProductionRetireWiring 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        char filtered[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
        {
            int f = 0;
            for (int64 i = 0; i < got; ++i) { if (chunk[i] != '\r') filtered[f++] = chunk[i]; }
            if (f > 0) out_text.Strcat(filtered, f);
        }
        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    { return strstr(src.c_str(), needle) != nullptr; }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin) return false;
        const char *end = strstr(begin, end_needle);
        if (!end) return false;
        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    // fail-closed：段落定位失败同样判不通过，绝不把「找不到」当成「不存在」。
    bool SegmentLacks(const AnsiString &src, const char *begin_needle,
                      const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin) return false;
        const char *end = strstr(begin, end_needle);
        if (!end) return false;
        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) == nullptr;
    }

    bool OrderedAfter(const AnsiString &src, const char *anchor,
                      const char *first, const char *second)
    {
        const char *base = strstr(src.c_str(), anchor);
        if (!base) return false;
        const char *p1 = strstr(base, first);
        if (!p1) return false;
        const char *p2 = strstr(base, second);
        if (!p2) return false;
        return p1 < p2;
    }

    template<typename H>
    H MakeHandle(const uint32 index, const uint64 generation)
    {
        typename H::SlotRef slot;
        slot.index      = index;
        slot.generation = generation;
        return H::Make(0x1234ull, slot);
    }

    // ── PW-1：请求簿的真实行为（纯 CPU，可直接跑）────────────────────────────
    void TestBookBehavior()
    {
        CredentialRetireBook book;

        Check(book.PendingCount() == 0, "PW-1a1 新簿为空");
        Check(!book.ParkIBO(BufferHandle()), "PW-1a2 无效句柄不得入簿");
        Check(!book.ParkTextureAsset(TextureHandle()), "PW-1a3 无效纹理句柄不得入簿");
        Check(book.PendingCount() == 0, "PW-1a4 无效 park 不留痕");

        const BufferHandle ibo1 = MakeHandle<BufferHandle>(1, 1);
        const BufferHandle ibo2 = MakeHandle<BufferHandle>(2, 1);
        const BufferHandle ibo3 = MakeHandle<BufferHandle>(3, 1);

        Check(ibo1.IsValid() && ibo2.IsValid() && ibo3.IsValid(), "PW-1a5 测试句柄本身有效");
        Check(book.ParkIBO(ibo1), "PW-1a6 有效句柄入簿成功");
        Check(book.ParkIBO(ibo1), "PW-1a7 重复 park 幂等返回成功");
        Check(book.IBORequests().GetCount() == 1, "PW-1a8 重复 park 不产生第二条");
        Check(book.PendingCount() == 1, "PW-1a9 总数只算一条");

        Check(book.ParkIBO(ibo2) && book.ParkIBO(ibo3), "PW-1a10 同列可登记多个身份");
        Check(book.IBORequests()[0] == ibo1 && book.IBORequests()[2] == ibo3,
              "PW-1a11 登记保持先后顺序");

        // 保序摘除：派发端按倒序遍历，摘掉中间项不得打乱其余项的相对顺序。
        book.RemoveIBOAt(1);
        Check(book.IBORequests().GetCount() == 2, "PW-1a12 摘除后数量减一");
        Check(book.IBORequests()[0] == ibo1 && book.IBORequests()[1] == ibo3,
              "PW-1a13 摘除保序（不是 swap-remove）");

        // 倒序遍历 + 就地摘除的安全性：这正是 DispatchCredentialRetires 的遍历形状。
        for (int i = book.IBORequests().GetCount() - 1; i >= 0; --i)
            book.RemoveIBOAt(i);
        Check(book.IBORequests().GetCount() == 0, "PW-1a14 倒序遍历可安全清空整列");

        // 五列互不串扰：128 位强类型载荷不做类型擦除。
        const PipelineHandle cp = MakeHandle<PipelineHandle>(1, 1);
        const TextureHandle  tx = MakeHandle<TextureHandle>(1, 1);

        Check(book.ParkVertexAttribBuffer(ibo1) && book.ParkDeviceBuffer(ibo2)
              && book.ParkComputePipeline(cp) && book.ParkTextureAsset(tx),
              "PW-1b1 五类各有独立列");
        Check(book.PendingCount() == 4, "PW-1b2 总数按列累加");
        Check(book.VertexAttribBufferRequests().GetCount() == 1 && book.DeviceBufferRequests().GetCount() == 1
              && book.ComputePipelineRequests().GetCount() == 1
              && book.TextureAssetRequests().GetCount() == 1 && book.IBORequests().GetCount() == 0,
              "PW-1b3 同一低字在不同列互不覆盖");
        Check(book.ComputePipelineRequests()[0] == cp && book.TextureAssetRequests()[0] == tx,
              "PW-1b4 各列保存自己的类型");

        book.RemoveVertexAttribBufferAt(0);
        book.RemoveDeviceBufferAt(0);
        book.RemoveComputePipelineAt(0);
        book.RemoveTextureAssetAt(0);
        Check(book.PendingCount() == 0, "PW-1b5 逐列摘除可清空");

        // 容量上限：满 ⇒ park 失败，调用方保持原 fail-closed 行为（绝不裸销毁）。
        CredentialRetireBook full;
        bool all_accepted = true;
        for (int i = 0; i < CredentialRetireBook::kMaxPendingPerKind; ++i)
            if (!full.ParkIBO(MakeHandle<BufferHandle>(1, static_cast<uint64>(i) + 1)))
                all_accepted = false;

        Check(all_accepted, "PW-1c1 上限之内逐条受理");
        Check(full.IBORequests().GetCount() == CredentialRetireBook::kMaxPendingPerKind,
              "PW-1c2 上限之内全部在册");
        Check(!full.ParkIBO(MakeHandle<BufferHandle>(1,
                  static_cast<uint64>(CredentialRetireBook::kMaxPendingPerKind) + 1)),
              "PW-1c3 超出上限必须拒绝（不得无界增长）");
        Check(full.ParkIBO(MakeHandle<BufferHandle>(1, 1)),
              "PW-1c4 满簿时重复 park 仍幂等成功（不占新位）");

        full.Clear();
        Check(full.PendingCount() == 0, "PW-1c5 Clear 清空全部列");
    }

    // ── PW-2：Buffer 释放由不可丢的受理承接；其他资源类别仍走凭据 park ──────
    void TestProducerPark(const AnsiString &buffer_src, const AnsiString &program_src,
                          const AnsiString &texture_src, const AnsiString &table_hdr,
                          const AnsiString &book_hdr)
    {
        const char *E_IBO = "BufferReleaseStatus BufferManager::ReleaseVertexAttribBuffer(";
        const char *E_VAB = "BufferReleaseStatus BufferManager::ReleaseDeviceBuffer(";
        const char *E_DEV = "\n}//namespace";
        const char *EXEC_BEGIN = "BufferLifecycleExecute BufferManager::ExecuteRetireThunk(";
        const char *EXEC_END   = "BufferHandle BufferManager::CommitManagedRegistration(";

        Check(SegmentContains(buffer_src, "BufferReleaseStatus BufferManager::ReleaseIBO(",
                              E_IBO, "RequestBufferRetirement("),
              "PW-2a1 ReleaseIBO 必须把意图交给不可丢的统一受理");
        Check(SegmentContains(buffer_src, "BufferReleaseStatus BufferManager::ReleaseVertexAttribBuffer(",
                              E_VAB, "RequestBufferRetirement("),
              "PW-2a2 ReleaseVertexAttribBuffer 必须把意图交给不可丢的统一受理");
        Check(SegmentContains(buffer_src, "BufferReleaseStatus BufferManager::ReleaseDeviceBuffer(",
                              E_DEV, "RequestBufferRetirement("),
              "PW-2a3 ReleaseDeviceBuffer 必须把意图交给不可丢的统一受理");

        Check(SegmentContains(buffer_src, EXEC_BEGIN, EXEC_END, "IsQuiesceProven()"),
              "PW-2a4 免票据依据只能是设备级静默事实或当帧真实凭据");
        Check(SegmentContains(buffer_src, EXEC_BEGIN, EXEC_END, "RetireQuiesced(handle, true"),
              "PW-2a5 静默退休必须经唯一授权的退休环");
        Check(!ContainsToken(buffer_src, "ParkIBO(")
                  && !ContainsToken(buffer_src, "ParkVertexAttribBuffer(")
                  && !ContainsToken(buffer_src, "ParkDeviceBuffer("),
              "PW-2a6 Buffer 释放不得再依赖可失败的临时 park（记录在发布前已建立）");

        Check(SegmentContains(program_src, "bool ShaderProgramManager::DestroyComputePipeline(",
                              "\n}", "credential_retire_book->ParkComputePipeline(handle)"),
              "PW-2b1 DestroyComputePipeline 未证明静默时 park");
        Check(SegmentContains(program_src, "bool ShaderProgramManager::DestroyComputePipeline(",
                              "\n}", "IsQuiesceProven()"),
              "PW-2b2 park 以静默证明为判据");
        Check(SegmentContains(program_src, "bool ShaderProgramManager::DestroyComputePipeline(",
                              "\n}", "BorrowCountOf(handle) != 0"),
              "PW-2b3 借用中整体拒绝的既有口径不变");
        Check(SegmentContains(program_src, "bool ShaderProgramManager::DestroyComputePipeline(",
                              "\n}", "return ReleaseComputePipeline(handle);"),
              "PW-2b4 park 失败仍退回原路径（未挂簿时行为不变）");
        Check(SegmentLacks(program_src, "bool ShaderProgramManager::ReleaseComputePipeline(",
                           "\n}", "credential_retire_book"),
              "PW-2b5 按身份销毁入口不接线（它由调用方显式承担静默前提）");

        Check(SegmentContains(texture_src, "void TextureManager::Destory(::hgl::render::vulkan::Texture *tex)",
                              "\n}", "texture_asset_table.FindHandleByTexture(tex)"),
              "PW-2c1 纹理卸载先反查资产句柄");
        Check(SegmentContains(texture_src, "void TextureManager::Destory(::hgl::render::vulkan::Texture *tex)",
                              "\n}", "credential_retire_book->ParkTextureAsset(asset_handle)"),
              "PW-2c2 反查命中才 park");
        Check(OrderedAfter(texture_src, "void TextureManager::Destory(::hgl::render::vulkan::Texture *tex)",
                           "credential_retire_book->ParkTextureAsset(asset_handle)",
                           "Release(tex);"),
              "PW-2c3 park 早于摘映射（句柄此刻仍可反查）");
        Check(SegmentContains(texture_src, "void TextureManager::Destory(::hgl::render::vulkan::Texture *tex)",
                              "\n}", "pending_texture_deletes_.Add(pending);"),
              "PW-2c4 既有 bindless / pending 逻辑不变");

        Check(SegmentContains(table_hdr, "TextureHandle FindHandleByTexture(",
                              "\n        }", "assets[i]->GetTexture() == tex"),
              "PW-2c5 反查按载荷指针比对");
        Check(SegmentContains(table_hdr, "TextureHandle FindHandleByTexture(",
                              "\n        }", "return TextureHandle();"),
              "PW-2c6 查不到返回无效句柄（不得伪造身份）");
        Check(SegmentLacks(table_hdr, "TextureHandle FindHandleByTexture(",
                           "\n        }", "delete"),
              "PW-2c7 反查是只读的，绝不销毁");

        Check(!ContainsToken(book_hdr, "GpuSubmissionToken"),
              "PW-2d1 簿只存句柄，绝不存 token");
        Check(!ContainsToken(book_hdr, "token_ ="),
              "PW-2d2 簿不得保存凭据副本");
        Check(ContainsToken(book_hdr, "kMaxPendingPerKind"),
              "PW-2d3 每类待派发有上限");
    }

    // ── PW-3：派发端只在有效凭据下派发，受理才摘簿 ───────────────────────────
    void TestDispatchAndPump(const AnsiString &ctx_src, const AnsiString &ctx_hdr)
    {
        const char *B_DISP = "uint32 GraphicsContext::DispatchCredentialRetires(";
        const char *E_DISP = "TextureManager *GraphicsContext::GetTextureManager()";
        const char *B_PUMP = "uint32 GraphicsContext::PumpAssetRetirement()";
        const char *E_PUMP = "uint32 GraphicsContext::DispatchCredentialRetires(";

        Check(ContainsToken(ctx_hdr, "CredentialRetireBook credential_retire_book_;"),
              "PW-3a1 簿是上下文的值成员（寿命覆盖全部模块）");
        Check(ContainsToken(ctx_hdr, "uint32 PumpAssetRetirement();"),
              "PW-3a2 暴露资产侧泵");
        Check(ContainsToken(ctx_hdr, "uint32 DispatchCredentialRetires(const ::hgl::render::vulkan::GpuSubmissionToken &token);"),
              "PW-3a3 派发入口只接收不可变凭据引用");

        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "if (!token.IsValid())"),
              "PW-3b1 无效凭据一条都不派发（fail-closed）");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "buffer_manager->RetireIBO(ibo[i], token,"),
              "PW-3b2 IBO 走带凭据入口");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "buffer_manager->RetireVertexAttribBuffer(vab[i], token,"),
              "PW-3b3 VertexAttribBuffer 走带凭据入口");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP,
                              "buffer_manager->RetireDeviceBuffer(dev[i], token,"),
              "PW-3b4 Buffer 走带凭据入口");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP,
                              "material_manager->RetireComputePipeline(cp[i], token,"),
              "PW-3b5 compute 走带凭据入口");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP,
                              "tex_manager->RetireTextureAsset(tex[i], token,"),
              "PW-3b6 纹理资产走带凭据入口");

        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "for (int i = ibo.GetCount() - 1; i >= 0; --i)"),
              "PW-3b7 倒序遍历（就地摘除不影响未处理项）");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "RetireResult::RejectedStale"),
              "PW-3b8 已失效身份必须摘除，不留永久残留");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "RetireResult::RetiredPendingUses"),
              "PW-3b9 他人仍在借用也算受理（只归还引用）");
        Check(SegmentLacks(ctx_src, B_DISP, E_DISP, "GpuSubmissionToken("),
              "PW-3b10 派发端不得重新组装凭据");
        Check(SegmentLacks(ctx_src, B_DISP, E_DISP, "FromRaw("),
              "PW-3b11 派发端不得用线格式往返伪造凭据");

        Check(SegmentContains(ctx_src, B_PUMP, E_PUMP,
                              "TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);"),
              "PW-3c1 预言机栈上装配设备级跟踪器，绝不长期持有 wrapper");
        Check(SegmentContains(ctx_src, B_PUMP, E_PUMP, "tex_manager->PumpTextureRetirement(&oracle)"),
              "PW-3c2 纹理资产泵有驱动者");
        Check(SegmentContains(ctx_src, B_PUMP, E_PUMP,
                              "material_manager->PumpShaderProgramRetirement(&oracle)"),
              "PW-3c3 着色器程序泵有驱动者");
        Check(SegmentContains(ctx_src, B_PUMP, E_PUMP,
                              "material_manager->PumpComputePipelineRetirement(&oracle)"),
              "PW-3c4 compute 泵有驱动者");
        Check(SegmentContains(ctx_src, B_PUMP, E_PUMP, "rp_manager->PumpPipelineRetirements(&oracle)"),
              "PW-3c5 渲染管线泵有驱动者");
        Check(SegmentLacks(ctx_src, B_PUMP, E_PUMP, ".Pump("),
              "PW-3c6 资产泵不得走会吞借用载荷的 Pump");

        Check(SegmentContains(ctx_src, "buffer_manager->SetBufferRetireRing(&buffer_retire_ring_);",
                              "resource_domain_manager = module_manager->GetOrCreate<SSBOBufferRegistry>();",
                              "buffer_manager->SetCredentialRetireBook(&credential_retire_book_);"),
              "PW-3d1 BufferManager 挂簿");
        Check(SegmentContains(ctx_src, "buffer_manager->SetBufferRetireRing(&buffer_retire_ring_);",
                              "resource_domain_manager = module_manager->GetOrCreate<SSBOBufferRegistry>();",
                              "material_manager->SetCredentialRetireBook(&credential_retire_book_);"),
              "PW-3d2 ShaderProgramManager 挂簿");
        Check(SegmentContains(ctx_src, "buffer_manager->SetBufferRetireRing(&buffer_retire_ring_);",
                              "resource_domain_manager = module_manager->GetOrCreate<SSBOBufferRegistry>();",
                              "tex_manager->SetCredentialRetireBook(&credential_retire_book_);"),
              "PW-3d3 TextureManager 挂簿");
    }

    // ── PW-4：帧边界是唯一派发点，凭据只取提交成功瞬间保存的 token ───────────
    void TestFrameBoundaryDriver(const AnsiString &runner_src)
    {
        const char *B = "void WorldRenderRunner::PumpRetirementAfterSubmit()";
        const char *E = "bool WorldRenderRunner::SubmitFrameToRenderTarget(";

        Check(SegmentContains(runner_src, B, E, "target->HasValidQueueSubmission()"),
              "PW-4a1 派发前先确认凭据确实来自成功提交");
        Check(SegmentContains(runner_src, B, E,
                              "graphics->DispatchCredentialRetires(target->GetLastQueueSubmission())"),
              "PW-4a2 凭据取提交瞬间保存的 token");
        Check(SegmentContains(runner_src, B, E, "graphics->PumpAssetRetirement();"),
              "PW-4a3 资产泵每帧有生产驱动者");
        Check(OrderedAfter(runner_src, B,
                           "graphics->DispatchCredentialRetires(",
                           "graphics->PumpAssetRetirement();"),
              "PW-4a4 先派发再泵（本帧受理的记录本帧即可推进）");
        Check(OrderedAfter(runner_src, B,
                           "graphics->PumpAssetRetirement();",
                           "if (!geometry_registry || !row_registry)"),
              "PW-4a5 资产退休不依赖 geometry / row 注册表是否存在");

        Check(SegmentLacks(runner_src, B, E, "GetRenderSubmissionSerial"),
              "PW-4b1 不得用渲染期序号当退休凭据");
        Check(SegmentLacks(runner_src, B, E, "row_registry->CollectRetiredRowPools"),
              "PW-4b2 运行期不得按提交计数清零复用行号");
        Check(SegmentLacks(runner_src, B, E, "GpuSubmissionToken("),
              "PW-4b3 帧边界不得重新组装凭据");
    }

    // ── PW-5：关闭期有界收敛，且必须早于模块销毁 ─────────────────────────────
    void TestCloseConvergence(const AnsiString &ctx_src)
    {
        Check(ContainsToken(ctx_src, "kAssetRetireClosePumpLimit"),
              "PW-5a1 关闭期资产泵有次数上限（不得死循环）");
        Check(OrderedAfter(ctx_src, "constexpr int kBufferRetireClosePumpLimit = 1024;",
                           "PumpAssetRetirement()", "SAFE_CLEAR(module_manager)"),
              "PW-5a2 资产收敛早于模块销毁（上传队列一亡凭据身份就查不到）");
        // 语义已收紧：残留请求必须阻塞关闭，不得整体清空冒充逐条交接。
        Check(OrderedAfter(ctx_src, "constexpr int kBufferRetireClosePumpLimit = 1024;",
                           "credential retire book not drained", "SAFE_CLEAR(module_manager)"),
              "PW-5a3 残留请求必须在模块销毁前阻塞关闭");
        Check(SegmentLacks(ctx_src, "constexpr int kAssetRetireClosePumpLimit = 1024;",
                           "report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;",
                           "credential_retire_book_.Clear();"),
              "PW-5a3b 关闭期不得用 Clear 冒充逐条交接");
        Check(OrderedAfter(ctx_src, "constexpr int kBufferRetireClosePumpLimit = 1024;",
                           "PumpBufferRetirement();", "PumpAssetRetirement()"),
              "PW-5a4 IBO 收敛仍在资产收敛之前（既有顺序不变）");
        Check(SegmentContains(ctx_src, "constexpr int kAssetRetireClosePumpLimit = 1024;",
                              "report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;",
                              "credential_retire_book_.PendingCount()"),
              "PW-5a5 残留请求数可观测（leak_and_report 口径）");
    }

    // ── PW-6：B 族受理侧兜底不得比 Release 更激进 ────────────────────────────
    void TestRowEvidenceFallback(const AnsiString &material_src, const AnsiString &table_hdr)
    {
        Check(SegmentContains(material_src, "void MaterialDataBlockAsset::MarkFailed(const char *reason, uint64_t submit_serial)",
                              "\n    }", "row_lease.RetireBounded(scene::MaterialDataRowRetireEpoch(submit_serial))"),
              "PW-6a1 有界退休仍是首选（原句一字未改）");
        Check(SegmentContains(material_src, "void MaterialDataBlockAsset::MarkFailed(const char *reason, uint64_t submit_serial)",
                              "\n    }", "row_lease.RetireByEvidence()"),
              "PW-6a2 被拒后按触碰记账再试一次（受理侧不再零调用）");
        Check(SegmentContains(material_src, "void MaterialDataBlockAsset::MarkFailed(const char *reason, uint64_t submit_serial)",
                              "\n    }", "row_lease.Release();"),
              "PW-6a3 两条证据路径都不受理时仍退回 pin");
        Check(SegmentLacks(material_src, "bool MaterialDataBlockAsset::RetireRows(",
                           "\n    }", "RetireByEvidence()"),
              "PW-6a4 RetireRows 被拒时保留租约（不得用会清租约的入口丢掉归还能力）");

        Check(SegmentContains(table_hdr, "bool Retire(scene::GlobalSSBOBufferRegistry *registry",
                              "int ClearAll", "lease->RetireByEvidence()"),
              "PW-6b1 自定义行台账被拒后也走证据兜底");
        Check(SegmentContains(table_hdr, "bool Retire(scene::GlobalSSBOBufferRegistry *registry",
                              "int ClearAll", "lease->Release();"),
              "PW-6b2 兜底失败仍退回 Release，不留无主行");
        Check(SegmentContains(table_hdr, "bool Retire(scene::GlobalSSBOBufferRegistry *registry",
                              "int ClearAll", "rows.DeleteByKey(id)"),
              "PW-6b3 无论受理与否都必须摘账");
        Check(SegmentContains(table_hdr, "int ClearAll", "hgl::UnorderedMap<EntityID",
                              "entry.second.RetireByEvidence()"),
              "PW-6b4 世界清理逐条走同一兜底");
    }

    /**
     * PW-8（L3-line-watermark）：线段缓冲替换的**有界退休**行为。
     *
     * 这是本批次唯一能脱离图形设备直接验证的部分：`FlushRetiredLineBuffers` 是纯
     * 阈值 + 原地压缩逻辑，条目载荷可以是 nullptr（本测试只用它验证判据与保序），
     * 因此「水位未到不放行 / 到了就放行 / 无凭据一条都不放 / 关闭期全放」都能在这里
     * 钉死，而不必依赖真机。
     *
     * 为什么必须钉 fail-closed：旧的实现要求 `WaitIdleResult()` 成功才允许销毁，
     * 换成阈值排期后，一旦阈值口径被写成「帧计数」或「当前提交序号」，就会在 GPU
     * 仍按 BDA 读取旧 VertexAttribBuffer 时回收内存。
     */
    void TestLineRetireWatermarkBehavior()
    {
        using hgl::ecs::detail::FlushRetiredLineBuffers;
        using hgl::ecs::detail::LineBufferRetireEpoch;
        using hgl::ecs::detail::RetiredLineBuffer;
        using hgl::ecs::detail::kLineBufferRetireEpochDelay;

        // PW-8a 阈值换算：无凭据 ⇒ 永久挂起；有凭据 ⇒ 提交序号 + 余量。
        Check(LineBufferRetireEpoch(0ull) == UINT64_MAX,
              "PW-8a 无凭据（序号 0）必须换算成 UINT64_MAX ⇒ 永久挂起");
        Check(LineBufferRetireEpoch(7ull) == 7ull + kLineBufferRetireEpochDelay,
              "PW-8a 有凭据必须换算成「提交序号 + 余量」");
        Check(kLineBufferRetireEpochDelay > 0ull,
              "PW-8a 余量必须为正（给「提交后隔帧才被引用」留保险）");

        // PW-8b 空表：无事可做。
        {
            ValueArray<RetiredLineBuffer> retired;
            Check(FlushRetiredLineBuffers(retired, UINT64_MAX, false) == 0,
                  "PW-8b 空表必须返回 0");
        }

        // PW-8c 未到水位不放行；到了的放行；保序保留未到期的。
        {
            ValueArray<RetiredLineBuffer> retired;
            retired.Add({ nullptr, nullptr, nullptr, 10ull });
            retired.Add({ nullptr, nullptr, nullptr, 20ull });
            retired.Add({ nullptr, nullptr, nullptr, UINT64_MAX });

            Check(FlushRetiredLineBuffers(retired, 15ull, false) == 1,
                  "PW-8c 只放行水位线已越过的条目");
            Check(retired.GetCount() == 2,
                  "PW-8c 未到期的条目必须留在表里");
            Check(retired[0].ready_epoch == 20ull && retired[1].ready_epoch == UINT64_MAX,
                  "PW-8c 压缩后必须保序");

            Check(FlushRetiredLineBuffers(retired, 20ull, false) == 1,
                  "PW-8c 水位线追平后必须放行该条目");
            Check(retired.GetCount() == 1 && retired[0].ready_epoch == UINT64_MAX,
                  "PW-8c 永久挂起条目不得被有限水位线放行");

            Check(FlushRetiredLineBuffers(retired, 0ull, false) == 0,
                  "PW-8c 无凭据水位线（0）不得放行任何条目");
        }

        // PW-8d 关闭/丢设备路径：全部放行。
        {
            ValueArray<RetiredLineBuffer> retired;
            retired.Add({ nullptr, nullptr, nullptr, UINT64_MAX });
            retired.Add({ nullptr, nullptr, nullptr, 4096ull });

            Check(FlushRetiredLineBuffers(retired, 0ull, true) == 2,
                  "PW-8d 静默已证明/设备已丢失时必须一次排空");
            Check(retired.GetCount() == 0, "PW-8d 排空后表必须为空");
        }
    }

    /**
     * PW-7：线条几何必须走托管创建，且发绘制前登记 VertexAttribBuffer 用途。
     *
     * 这两条是源码契约（线条管线需要真实设备与 ECS 上下文，`src/ecs/tests` 下没有）。
     * 它们保证：几何创建点把 BufferManager 传进去（否则 VertexAttribBuffer 没有本体身份，
     * 既不能登记用途也拿不到份额），并且两个 Draw 入口都在发命令前调用登记、
     * 失败即 return（不得只告警后继续画）。
     */
    void TestLineGeometryWiring(const AnsiString &line_common_src,
                                const AnsiString &line_src,
                                const AnsiString &simple_line_src)
    {
        Check(SegmentContains(line_common_src, "bool LineBufferCandidate::Create",
                              "GeometryDataBuffer *", "scene::BufferManager *bm"),
              "PW-7a1 候补创建必须接收 BufferManager");
        Check(SegmentContains(line_common_src, "bool LineBufferCandidate::Create",
                              "GeometryDataBuffer::Update", "bm,"),
              "PW-7a2 几何创建必须把 BufferManager 传给 CreateGeometry（托管路径）");
        Check(SegmentContains(line_common_src, "bool RecordGeometryReadUses",
                              "}//namespace hgl::ecs::detail",
                              "IsUsableResourceIdentity"),
              "PW-7b1 用途登记必须先判身份可用");
        Check(SegmentContains(line_common_src, "bool RecordGeometryReadUses",
                              "}//namespace hgl::ecs::detail",
                              "RecordResourceUse(key, ::hgl::render::vulkan::ResourceUsage::Read, lease)"),
              "PW-7b2 必须以 Read 用途登记 VertexAttribBuffer");
        Check(SegmentContains(line_common_src, "bool RecordGeometryReadUses",
                              "}//namespace hgl::ecs::detail",
                              "geometry->GetIBO()") &&
              SegmentContains(line_common_src, "geometry->GetIBO()",
                              "}//namespace hgl::ecs::detail",
                              "ibo->GetResourceIdentity()"),
              "PW-7b3 索引缓冲必须与 VertexAttribBuffer 一同登记读取用途，含 IBO 的几何不得漏账");

        Check(SegmentContains(line_src, "void LineRenderPipeline::LineBuffer::Draw",
                              "cmd->DrawMeshTasks(",
                              "RecordGeometryReadUses(cmd, geometry)"),
              "PW-7c1 Line 发命令前必须登记几何用途");
        Check(SegmentContains(line_src, "void LineRenderPipeline::LineBuffer::Draw",
                              "cmd->DrawMeshTasks(",
                              "return;"),
              "PW-7c2 Line 登记失败必须放弃绘制");
        Check(SegmentContains(simple_line_src, "void SimpleLineRenderPipeline::LineBuffer::Draw",
                              "cmd->DrawMeshTasks(",
                              "RecordGeometryReadUses(cmd, geometry)"),
              "PW-7d1 SimpleLine 发命令前必须登记几何用途");
        Check(SegmentContains(simple_line_src, "void SimpleLineRenderPipeline::LineBuffer::Draw",
                              "cmd->DrawMeshTasks(",
                              "return;"),
              "PW-7d2 SimpleLine 登记失败必须放弃绘制");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestProductionRetireWiring"));

    TestBookBehavior();
    TestLineRetireWatermarkBehavior();

    AnsiString buffer_src, program_src, texture_src, table_hdr, book_hdr;
    AnsiString ctx_src, ctx_hdr, runner_src, material_src, row_table_hdr;
    AnsiString line_common_src, line_src, simple_line_src;
    AnsiString dynamic_src;

    if (!ReadSource(OS_TEXT("src/ecs/support/dynamic/DynamicMeshRenderPipeline.cpp"), dynamic_src)
        || !ReadSource(OS_TEXT("src/Scene/module/BufferManager.cpp"), buffer_src)
        || !ReadSource(OS_TEXT("src/Scene/module/ShaderProgramManager.cpp"), program_src)
        || !ReadSource(OS_TEXT("src/Scene/module/TextureManager.cpp"), texture_src)
        || !ReadSource(OS_TEXT("inc/hgl/scene/module/TextureAssetTable.h"), table_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/scene/core/CredentialRetireBook.h"), book_hdr)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src)
        || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), ctx_hdr)
        || !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), runner_src)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/MaterialDataBlockAsset.cpp"), material_src)
        || !ReadSource(OS_TEXT("inc/hgl/ecs/support/storage/InstanceCustomDataRowTable.h"), row_table_hdr)
        || !ReadSource(OS_TEXT("src/ecs/support/line/LineBufferCommon.cpp"), line_common_src)
        || !ReadSource(OS_TEXT("src/ecs/support/line/LineRenderPipeline.cpp"), line_src)
        || !ReadSource(OS_TEXT("src/ecs/support/line/SimpleLineRenderPipeline.cpp"), simple_line_src))
    {
        GLogError(u8"TestProductionRetireWiring: 源文件必须可读（从仓库根运行本测试）");
        return 1;
    }

    TestProducerPark(buffer_src, program_src, texture_src, table_hdr, book_hdr);
    TestDispatchAndPump(ctx_src, ctx_hdr);
    TestFrameBoundaryDriver(runner_src);
    TestCloseConvergence(ctx_src);
    TestRowEvidenceFallback(material_src, row_table_hdr);
    TestLineGeometryWiring(line_common_src, line_src, simple_line_src);

    Check(ContainsToken(dynamic_src, "DeclareFullCoverage"),
          "动态网格版本必须声明完整用途覆盖后再依赖用途索引退休");
    Check(ContainsToken(dynamic_src, "CloseIdentity")
          && ContainsToken(dynamic_src, "ResourceUseIndexAccess"),
          "动态网格退休必须先关闭身份准入并查询用途索引");
    Check(!ContainsToken(dynamic_src, "GetGraphicsSubmitSerial")
          && !ContainsToken(dynamic_src, "GetProvenCompletedSerial")
          && !ContainsToken(dynamic_src, "MakeRetireEpoch"),
          "动态网格不得再用跨 wrapper 提交计数或水位作为退休证明");

    Check(SegmentContains(dynamic_src,
                          "bool DynamicMeshRenderPipeline::DeclareSharedBufferCoverage()",
                          "bool DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission()",
                          "DeclareFullCoverage(identity_l2w_->GetResourceIdentity())")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::DeclareSharedBufferCoverage()",
                             "bool DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission()",
                             "DeclareFullCoverage(identity_l2w_index_->GetResourceIdentity())")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::DeclareSharedBufferCoverage()",
                             "bool DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission()",
                             "DeclareFullCoverage(draw_count_buffer_->GetResourceIdentity())"),
          "动态网格共享缓冲必须逐个声明完整用途覆盖");
    Check(SegmentContains(dynamic_src,
                          "bool DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission()",
                          "bool DynamicMeshRenderPipeline::SharedBuffersUseIsRetired()",
                          "CloseIdentity(identity_l2w_->GetResourceIdentity())")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission()",
                             "bool DynamicMeshRenderPipeline::SharedBuffersUseIsRetired()",
                             "CloseIdentity(identity_l2w_index_->GetResourceIdentity())")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::CloseSharedBufferUseAdmission()",
                             "bool DynamicMeshRenderPipeline::SharedBuffersUseIsRetired()",
                             "CloseIdentity(draw_count_buffer_->GetResourceIdentity())"),
          "动态网格共享缓冲必须关闭各自身份准入");
    Check(SegmentContains(dynamic_src,
                          "bool DynamicMeshRenderPipeline::SharedBuffersUseIsRetired()",
                          "bool DynamicMeshRenderPipeline::ForgetSharedBufferIdentities()",
                          "is_empty(identity_l2w_)")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::SharedBuffersUseIsRetired()",
                             "bool DynamicMeshRenderPipeline::ForgetSharedBufferIdentities()",
                             "is_empty(identity_l2w_index_)")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::SharedBuffersUseIsRetired()",
                             "bool DynamicMeshRenderPipeline::ForgetSharedBufferIdentities()",
                             "is_empty(draw_count_buffer_)"),
          "动态网格共享缓冲必须按用途证据确认收敛后退休");
    Check(SegmentContains(dynamic_src,
                          "bool DynamicMeshRenderPipeline::ForgetSharedBufferIdentities()",
                          "bool DynamicMeshRenderPipeline::PrepareFrame()",
                          "forget(identity_l2w_)")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::ForgetSharedBufferIdentities()",
                             "bool DynamicMeshRenderPipeline::PrepareFrame()",
                             "forget(identity_l2w_index_)")
          && SegmentContains(dynamic_src,
                             "bool DynamicMeshRenderPipeline::ForgetSharedBufferIdentities()",
                             "bool DynamicMeshRenderPipeline::PrepareFrame()",
                             "forget(draw_count_buffer_)"),
          "动态网格共享缓冲销毁前必须注销全部身份");
    Check(ContainsToken(dynamic_src, "transform_index_pool_.Shutdown(terminal_close_proof)")
          && ContainsToken(dynamic_src, "transform_index_pool_.Release()"),
          "变换索引范围池必须按证据关闭并在释放后支持重新初始化");
    Check(ContainsToken(dynamic_src, "record_shared_use(draw_count_buffer_->GetResourceIdentity()")
          && ContainsToken(dynamic_src, "record_shared_use(identity_l2w_->GetResourceIdentity()")
          && ContainsToken(dynamic_src, "record_shared_use(identity_l2w_index_->GetResourceIdentity()")
          && OrderedAfter(dynamic_src, "const auto record_shared_use",
                          "record_shared_use(draw_count_buffer_->GetResourceIdentity()",
                          "DrawMeshTasksIndirectCount("),
          "动态网格绘制前必须登记共享缓冲读取用途");
    Check(ContainsToken(dynamic_src, "record->transform_binding.BindForRecord(*context_, cmd, matrix_addr, index_addr)")
          && ContainsToken(dynamic_src, "PushRootAddressesWithRawTransform"),
          "挂载动态网格必须绑定真实矩阵索引范围并下发原始矩阵地址");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestProductionRetireWiring: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestProductionRetireWiring: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}