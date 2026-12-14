#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/VKGeometry.h>

namespace hgl::scene
{
    Geometry * GeometryFactory::Create(const AnsiString &name, GeometryData *data)
    {
        return new Geometry(name, data);
    }

    void GeometryFactory::Destroy(Geometry *geometry)
    {
        delete geometry;
    }
}//namespace hgl::scene
