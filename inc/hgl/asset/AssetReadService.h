#pragma once

#include <hgl/asset/AssetRequestBroker.h>
#include <hgl/asset/LoadedFileHandler.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    class LoadedFileManager;
}

namespace hgl::asset
{
    /**
     * Shared CPU byte-read owner for one LoadedFileManager. Worlds subscribe and cancel
     * independently; an underlying read is submitted once per active key and cancelled
     * only when its last subscription leaves. Parsing and GPU assembly stay outside.
     */
    class AssetReadService final : public LoadedFileHandler, public AssetRequestExecutor
    {
    private:
        struct Job
        {
            FileLoadId     file_id = 0;
            AssetTaskId    task_id = 0;
            uint64         generation = 0;
        };

        LoadedFileManager *manager = nullptr;
        AssetRequestBroker broker;
        ValueArray<Job> jobs;
        bool accepting = true;

    public:
        struct ReadStats
        {
            uint64 submitted_reads = 0;
            uint64 completed_reads = 0;
            uint64 failed_reads = 0;
            uint64 cancelled_reads = 0;
        };

    private:
        ReadStats read_stats;

        int FindJob(FileLoadId file_id)const;
        bool ExecuteSubmit(AssetTaskId task, uint64 generation,
                           const AnsiString &identity);

    public:
        explicit AssetReadService(LoadedFileManager *manager);
        ~AssetReadService() override;

        AssetReadService(const AssetReadService &) = delete;
        AssetReadService &operator=(const AssetReadService &) = delete;

        static bool MakeModelReadKey(const AnsiString &uri, AnsiString &out_identity);

        AssetSubscriptionId Subscribe(const AnsiString &identity, const AnsiString &variant,
                                      AssetTaskId *out_task = nullptr,
                                      uint64 *out_generation = nullptr);
        bool Cancel(AssetSubscriptionId subscription);
        bool Retry(AssetSubscriptionId subscription, uint64 *out_new_generation = nullptr);
        int DispatchPending();
        int Pump();
        int Collect();
        void Shutdown();

        bool GetSubscriptionSnapshot(AssetSubscriptionId subscription,
                                     AssetTaskSnapshot &out)const;
        const AssetRequestBroker &GetBroker()const { return broker; }
        int GetJobCount()const { return jobs.GetCount(); }
        bool IsAccepting()const { return accepting; }
        const ReadStats &GetStats()const { return read_stats; }

    public: // LoadedFileHandler
        void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file) override;
        void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error) override;
        void OnFileCancelled(const FileLoadTicket &ticket) override;

    public: // AssetRequestExecutor
        bool Submit(AssetTaskId task, uint64 generation,
                    const AnsiString &identity, const AnsiString &variant) override;
        void Cancel(AssetTaskId task, uint64 generation) override;
    };
}//namespace hgl::asset
