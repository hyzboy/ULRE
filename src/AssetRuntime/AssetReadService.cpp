#include <hgl/asset/AssetReadService.h>

#include <hgl/asset/AssetByteSource.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/asset/LoadedFile.h>
#include <hgl/asset/LoadedFileManager.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/utf.h>

#include <climits>
#include <cstdint>

namespace hgl::asset
{
    namespace
    {
        AnsiString PathKey(const OSString &path)
        {
            const U8String u8 = ToU8String(path);
            return AnsiString(reinterpret_cast<const char *>(u8.c_str()), u8.Length());
        }
    }

    AssetReadService::AssetReadService(LoadedFileManager *file_manager)
        : manager(file_manager)
    {
        accepting = manager != nullptr;
    }

    AssetReadService::~AssetReadService()
    {
        Shutdown();
    }

    bool AssetReadService::MakeModelReadKey(const AnsiString &uri, AnsiString &out_identity)
    {
        if (uri.Length() <= 0)
            return false;

        OSString key_path = ToOSString(uri.c_str());
        OSString physical;

        if (scene::ResolveAssetPhysicalPath(key_path, physical))
            key_path = MakeLoadedFileAbsKey(physical);

        out_identity = PathKey(key_path);
        return out_identity.Length() > 0;
    }

    int AssetReadService::FindJob(FileLoadId file_id) const
    {
        for (int i = 0; i < jobs.GetCount(); ++i)
            if (jobs[i].file_id == file_id)
                return i;
        return -1;
    }

    AssetSubscriptionId AssetReadService::Subscribe(const AnsiString &identity,
                                                     const AnsiString &variant,
                                                     AssetTaskId *out_task,
                                                     uint64 *out_generation)
    {
        if (!accepting)
            return 0;
        return broker.Subscribe(identity, variant, out_task, out_generation);
    }

    bool AssetReadService::Cancel(AssetSubscriptionId subscription)
    {
        AssetTaskId task = 0;
        uint64 generation = 0;
        if (!broker.Cancel(subscription, &task, &generation))
            return false;
        if (task != 0)
            Cancel(task, generation);
        return true;
    }

    bool AssetReadService::Retry(AssetSubscriptionId subscription, uint64 *out_new_generation)
    {
        if (!accepting)
            return false;
        return broker.Retry(subscription, out_new_generation);
    }

    int AssetReadService::DispatchPending()
    {
        if (!accepting || !manager)
            return 0;
        return broker.DispatchPending(this);
    }

    int AssetReadService::Pump()
    {
        return manager ? manager->Pump() : 0;
    }

    int AssetReadService::Collect()
    {
        return manager ? manager->Collect() : 0;
    }

    void AssetReadService::Shutdown()
    {
        accepting = false;

        while (broker.GetSubscriptionCount() > 0)
        {
            AssetSubscriptionId subscription = 0;
            if (!broker.GetSubscriptionIdAt(0, subscription) || !Cancel(subscription))
                break;
        }

        broker.Clear();
        jobs.Clear();
    }

    bool AssetReadService::GetSubscriptionSnapshot(AssetSubscriptionId subscription,
                                                    AssetTaskSnapshot &out) const
    {
        return broker.GetSubscriptionSnapshot(subscription, out);
    }

    bool AssetReadService::Submit(AssetTaskId task, uint64 generation,
                                  const AnsiString &identity, const AnsiString &variant)
    {
        (void)variant;
        return accepting && ExecuteSubmit(task, generation, identity);
    }

    bool AssetReadService::ExecuteSubmit(AssetTaskId task, uint64 generation,
                                         const AnsiString &identity)
    {
        if (!manager || identity.Length() <= 0)
            return false;

        OSString key_path = ToOSString(identity.c_str());
        OSString physical;
        io::AsyncFileByteSource *source = nullptr;

        if (scene::ResolveAssetPhysicalPath(key_path, physical))
        {
            key_path = physical;
        }
        else
        {
            const AssetURI uri = AssetURI::Parse(key_path, AssetType::Model);
            OSString route;
            scene::GetAssetMountRoot(uri.pack_name, route);
            source = new AssetURIByteSource(route, uri);
        }

        const FileLoadId file_id = manager->Submit(key_path, this,
                                                   io::AsyncFilePriority::Normal,
                                                   nullptr, source);
        if (file_id == 0)
            return false;

        Job *job = jobs.Add();
        job->file_id = file_id;
        job->task_id = task;
        job->generation = generation;
        ++read_stats.submitted_reads;
        return true;
    }

    void AssetReadService::Cancel(AssetTaskId task, uint64 generation)
    {
        for (int i = 0; i < jobs.GetCount(); ++i)
        {
            const Job job = jobs[i];
            if (job.task_id == task && job.generation == generation)
            {
                if (manager)
                    manager->Cancel(job.file_id);
                return;
            }
        }
    }

    void AssetReadService::OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file)
    {
        const int index = FindJob(ticket.id);
        if (index < 0)
            return;

        const Job job = jobs[index];
        jobs.DeleteSwap(index);

        const uint64 size = file ? file->GetSize() : 0;
        if (!file || size == 0 || size > static_cast<uint64>(UINT32_MAX))
        {
            ++read_stats.failed_reads;
            broker.Complete(job.task_id, job.generation, false);
            return;
        }

        ++read_stats.completed_reads;
        broker.Complete(job.task_id, job.generation, true, file->GetData(),
                        static_cast<uint32>(size));
    }

    void AssetReadService::OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error)
    {
        (void)error;
        const int index = FindJob(ticket.id);
        if (index < 0)
            return;

        const Job job = jobs[index];
        jobs.DeleteSwap(index);
        ++read_stats.failed_reads;
        broker.Complete(job.task_id, job.generation, false);
    }

    void AssetReadService::OnFileCancelled(const FileLoadTicket &ticket)
    {
        const int index = FindJob(ticket.id);
        if (index >= 0)
        {
            jobs.DeleteSwap(index);
            ++read_stats.cancelled_reads;
        }
    }
}//namespace hgl::asset
