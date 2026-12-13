#include <hgl/graph/geo/GeometryFactory.h>
#include <hgl/graph/geo/VKGeometry.h>

namespace hgl::graph
{
    Geometry * GeometryFactory::Create(const AnsiString &name, GeometryData *data)
    {
        return new Geometry(name, data);
    }

    void GeometryFactory::Destroy(Geometry *geometry)
    {
        delete geometry;
    }
}//namespace hgl::graph
