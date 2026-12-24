#include<hgl/scene/tile/TileData.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/scene/module/TextureManager.h>



namespace hgl::scene
{
    TileData::TileData(TextureManager *tm,::hgl::vulkan::Texture2D *tt,const uint tw,const uint th)
    {
        tex_manager=tm;

        tile_texture=tt;

        tile_width=tw;
        tile_height=th;

        tile_rows=tile_texture->GetHeight()/tile_height;
        tile_cols=tile_texture->GetWidth()/tile_width;

        tile_max_count=tile_rows*tile_cols;
        tile_count=0;

        to_pool.CreateIdleIDs(tile_max_count);
        {
            int col=0,row=0;
            TileObject to;
            auto to_idle_ids=to_pool.GetIdleIDSnapshot();

            for(int idle_id:to_idle_ids)
            {
                to.id=idle_id;

                to.col  =col;
                to.row  =row;

                to.uv_pixel.Set(col*tile_width,
                                row*tile_height,
                                0,
                                0);

                to_pool.WriteValueByID(to,idle_id);

                ++col;

                if(col==tile_cols)
                {
                    ++row;
                    col=0;
                }
            }
        }

        tile_bytes=::hgl::vulkan::GetImageBytes(tile_texture->GetFormat(),tile_width*tile_height);

        tile_buffer=tex_manager->CreateTransferSourceBuffer(tile_bytes*tile_max_count);

        commit_ptr=nullptr;
    }

    TileData::~TileData()
    {
        ::hgl::vulkan::BufferLifecycleAccess::Destroy(tile_buffer);
        tile_buffer = nullptr;
        //SAFE_CLEAR(tile_texture);     //TextureManager会自动管理Texture对象的生命周期，所以不需要在这里删除
    }

    void TileData::BeginCommit()
    {
        commit_list.Clear();
        auto *gpu = tile_buffer->GetGPUBuffer();
        commit_ptr=(uint8 *)gpu->Map(0, gpu->GetSize());

        memset(commit_ptr,255,tile_bytes*tile_max_count);  //清除所有数据
    }

    int TileData::EndCommit()
    {
        const int commit_count=commit_list.GetCount();

        if(commit_count<=0)
            return -1;

        tile_buffer->GetGPUBuffer()->Unmap();
        commit_ptr=nullptr;

        if(!tex_manager->ChangeTexture2D(tile_texture,tile_buffer,commit_list))
            return -2;

        const int result=commit_list.GetCount();

        commit_list.Clear();
        return result;
    }

    bool TileData::CommitTile(TileObject *obj,const void *data,const uint bytes,int ctw,int cth)
    {
        if(!commit_ptr)return(false);
        if(!obj||!data||!bytes||ctw<=0||cth<=0)
            return(false);

        obj->uv_pixel.SetSize(  (ctw==-1)?tile_width:ctw,
                                (cth==-1)?tile_height:cth);

        UVFloatFromPixel(   obj->uv_float,
                            obj->uv_pixel,
                            tile_texture->GetWidth(),
                            tile_texture->GetHeight());

        const int commit_count=commit_list.GetCount();

        if(commit_count>=tile_max_count)      //理论上不可能
            return(false);

        memcpy(commit_ptr,data,bytes);
        commit_ptr+=bytes;

        Image2DRegion ir;

        ir.left     =obj->uv_pixel.GetLeft();
        ir.top      =obj->uv_pixel.GetTop();
        ir.width    =obj->uv_pixel.GetWidth();
        ir.height   =obj->uv_pixel.GetHeight();
        ir.bytes    =bytes;

        commit_list.Add(ir);

        return(true);
    }

    /**
    * 增加一个Tile
    * @param data 图形原始数据
    * @param bytes 图形原始数据字节数
    * @param ctw 当前tile宽度,-1表示等同全局设置
    * @param cth 当前tile高度,-1表示等同全局设置
    * @return 为增加的Tile创建的对象
    */
    TileObject *TileData::Commit(const void *data,const uint bytes,const int ctw,const int cth)
    {
        if(!commit_ptr)return(nullptr);
        if(!data||!bytes||ctw<=0||cth<=0)
            return(nullptr);

        TileObject *to=to_pool.GetIdleValuePointer();

        if(!to)
            return(nullptr);

        CommitTile(to,data,bytes,ctw,cth);

        tile_count++;
        return(to);
    }

    /**
        * 获取一个TileObject
        */
    TileObject *TileData::Acquire()
    {
        return to_pool.GetIdleValuePointer();
    }

    /**
    * 提交一个纯色 Tile：整个 tile 区域填 0xFF(图集 SDF "内部为正"⇒ 恒不透明)。
    * 与 CommitTile 同构，但源数据用 0xFF 直接填充暂存区，省去调用方缓冲区。
    * 必须在 BeginCommit / EndCommit 之间调用。
    */
    TileObject *TileData::CommitSolid()
    {
        if(!commit_ptr)       return(nullptr);
        if(tile_bytes==0)     return(nullptr);

        if(commit_list.GetCount()>=(int)tile_max_count)     //理论上不可能
            return(nullptr);

        TileObject *to=to_pool.GetIdleValuePointer();

        if(!to)
            return(nullptr);

        to->uv_pixel.SetSize(tile_width,tile_height);

        UVFloatFromPixel(   to->uv_float,
                            to->uv_pixel,
                            tile_texture->GetWidth(),
                            tile_texture->GetHeight());

        memset(commit_ptr,255,tile_bytes);      //整块填为不透明
        commit_ptr+=tile_bytes;

        Image2DRegion ir;

        ir.left   =to->uv_pixel.GetLeft();
        ir.top    =to->uv_pixel.GetTop();
        ir.width  =to->uv_pixel.GetWidth();
        ir.height =to->uv_pixel.GetHeight();
        ir.bytes  =tile_bytes;

        commit_list.Add(ir);

        tile_count++;
        return(to);
    }

    /**
    * 删除一个Tile
    * @param obj 要删除的Tile的对象指针
    * @return 删除是否成功
    */
    bool TileData::Delete(TileObject *obj)
    {
        if(!obj)return(false);

        return to_pool.ReleaseIDs(&(obj->id))>0;
    }

    /**
    * 更改一个Tile的数据内容
    * @param obj 要更改的Tile的对象指针
    * @param data 图形原始数据
    * @param bytes 图形原始数据字节数
    * @param ctw 当前tile宽度,-1表示等同全局设置
    * @param cth 当前tile高度,-1表示等同全局设置
    * @return 更改是否成功
    */
    bool TileData::Change(TileObject *obj,const void *data,const uint bytes,const int ctw,const int cth)
    {
        if(!commit_ptr)return(false);
        if(!obj||!data||!bytes||ctw<=0||cth<=0)
            return(false);

        if(!to_pool.IsIDActive(obj->id))
            return(false);

        return CommitTile(obj,data,bytes,ctw,cth);
    }

    /**
    * 清除所有Tile数据
    */
    void TileData::Clear()
    {
        to_pool.ReleaseAllActiveIDs();
    }
}//namespace hgl::scene
