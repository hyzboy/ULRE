#pragma once

#include<hgl/graph/module/GraphModule.h>
#include<hgl/graph/geo/VKGeometry.h>
#include<hgl/type/ObjectManager.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/graph/geo/VertexDataManager.h>

namespace hgl::graph{

class Geometry;

using GeometryID=int;

GRAPH_MODULE_CLASS(GeometryManager)
{
private:

    AutoIdObjectManager<GeometryID,Geometry> rm_geometry;              ///<图元合集
    ManagedArray<VertexDataManager> vertex_data_managers;

    GeometryManager(GraphicsContext *);
    virtual ~GeometryManager()=default;

    friend class GraphModuleManager;

public:

    GeometryID  Add         (Geometry *        p   ){return rm_geometry.Add(p);}
    Geometry *  GetGeometry (const GeometryID &id  ){return rm_geometry.Get(id);}
    void        Release     (Geometry *        p   ){rm_geometry.Release(p);}

    /// Returns a borrowed pool, released after geometry assets during graphics shutdown.
    VertexDataManager *CreateVertexDataManager(const GeometryVertexFormat &);

    void Release() override;
};//class GeometryManager

}//namespace hgl::graph
