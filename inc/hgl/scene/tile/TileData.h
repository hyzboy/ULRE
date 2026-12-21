#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/type/ActiveDataManager.h>
#include<hgl/scene/data/BitmapData.h>
#include<hgl/scene/data/ImageRegion.h>
#include<hgl/scene/tile/TileObject.h>
#include<hgl/render/vulkan/VKTexture.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class TextureManager;

    /**
    * TileData是一种处理大量等同尺寸及格式贴图的管理机制，程序会自动根据显卡最大贴图处理能力来创建尽可能符合需求的贴图。(注：Tile的大小不必符合2次幂)
    * Tile的增加或删除，程序会自动排序，尽可能小的减少I/O消耗。
    */
    class TileData                                                                                                 ///Tile纹理管理
    {
        TextureManager *tex_manager;

    protected:

        ::hgl::render::vulkan::Texture2D *tile_texture;                                                                                    ///<TileData所用的纹理对象

        ActiveDataManager<TileObject> to_pool;                                                                      ///<Tile对象池

        uint tile_width,tile_height;                                                                                ///<Tile的宽和高
        uint tile_bytes;                                                                                            ///<一个tile字节数
        uint tile_count,tile_max_count;                                                                             ///<当前Tile数量与最大数量
        uint tile_rows,tile_cols;                                                                                   ///<贴图中可用的Tile行数和列数

    protected:

        ::hgl::render::vulkan::Buffer *tile_buffer;                                                                                     ///<Tile暂存缓冲区

        ValueArray<Image2DRegion> commit_list;
        uint8 *commit_ptr;

        bool CommitTile(TileObject *,const void *,const uint,const int,const int);                                  ///<提交一个Tile数据

    public:

        int         GetWidth    ()const{return tile_width;}                                                         ///<取得Tile宽
        int         GetHeight   ()const{return tile_height;}                                                        ///<取得Tile高
        int         GetCount    ()const{return tile_count;}                                                         ///<取得Tile数量
        int         GetMaxCount ()const{return tile_max_count;}                                                     ///<取得Tile最大数量
        int         GetFreeCount()const{return tile_max_count-tile_count;}                                          ///<取得空余Tile数量

        ::hgl::render::vulkan::Texture2D * GetTexture  ()const{return tile_texture;}                                                       ///<取得贴图

    public:

        TileData(TextureManager *,::hgl::render::vulkan::Texture2D *,const uint tw,const uint th);
        virtual ~TileData();

        void BeginCommit();

        TileObject *Commit(const void *,const uint,const int=-1,const int=-1);                                      ///<提交一个Tile
        TileObject *Commit(BitmapData *bmp){return this->Commit(bmp->data,bmp->total_bytes,bmp->width,bmp->height);}///<提交一个Tile

        TileObject *Acquire();                                                                                      ///<请求一个Tile
        bool        Change(TileObject *,const void *,const uint,const int=-1,const int=-1);                         ///<更改一个Tile的数据内容

        /**
        * 提交一个纯色 Tile(整块填满不透明像素，用作画线/画块等纯色 TILE)
        *
        * 图集采用 SDF "内部为正"约定：texel=0xFF 表示深处内部，采样恒得满不透明。
        * 需在 BeginCommit / EndCommit 之间调用。
        * @return 新建的 TileObject；图集无空位或未处于提交窗口时返回 nullptr
        */
        TileObject *CommitSolid();                                                                                  ///<提交一个纯色Tile

        int  EndCommit();

        bool Delete(TileObject *);                                                                                  ///<删除一个Tile
        void Clear();                                                                                               ///<清除Tile数据
    };//class TileData
}//namespace hgl::scene
