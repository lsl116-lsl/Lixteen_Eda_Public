#include "step_geometry.h"
#include <cmath>
#include <mutex>
#include <sstream>
#include <string>

#ifdef LIXTEEN_HAS_OCCT
#include <BRepBndLib.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <Poly_Triangulation.hxx>
#include <TopoDS_Face.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <STEPControl_Reader.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#endif

namespace lixteen::library
{
// Produce a preview from the same B-rep when a vendor's OBJ is a different
// housing revision. VRML coordinates are in KiCad's 0.1 inch units.
std::string StepPreviewWrl(std::string_view bytes)
{
#ifdef LIXTEEN_HAS_OCCT
    if (bytes.empty() || bytes.size()>64*1024*1024) return {};
    try
    {
        STEPControl_Reader reader;
        std::istringstream in{std::string(bytes)};
        if (reader.ReadStream("preview.step",in)!=IFSelect_RetDone || reader.TransferRoots()<=0) return {};
        const auto shape=reader.OneShape();
        if (shape.IsNull()) return {};
        BRepMesh_IncrementalMesh mesh(shape,.01,false,.18,false);
        if (!mesh.IsDone()) return {};
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out.precision(10);
        out<<"#VRML V2.0 utf8\n";
        int count=0;
        for (TopExp_Explorer it(shape,TopAbs_FACE);it.More();it.Next())
        {
            auto face=TopoDS::Face(it.Current());
            TopLoc_Location location;
            const auto data=BRep_Tool::Triangulation(face,location);
            if (data.IsNull()) return {};
            const auto transform=location.Transformation();
            double z0=1e9,z1=-1e9;
            std::ostringstream points;
            points.imbue(std::locale::classic());
            points.precision(10);
            for (int i=1;i<=data->NbNodes();++i)
            {
                auto p=data->Node(i).Transformed(transform);
                z0=std::min(z0,p.Z()); z1=std::max(z1,p.Z());
                points<<p.X()/2.54<<" "<<p.Y()/2.54<<" "<<p.Z()/2.54<<",\n";
            }
            out<<"Shape { appearance Appearance { material Material { diffuseColor "
               <<(z0<-.01 || z1>2.51 ? "0.82 0.62 0.23" : "0.16 0.19 0.22")
               <<" } } geometry IndexedFaceSet { solid FALSE coord Coordinate { point [\n"
               <<points.str()<<"] } coordIndex [\n";
            for (int i=1;i<=data->NbTriangles();++i)
            {
                int a,b,c;
                data->Triangle(i).Get(a,b,c);
                if (face.Orientation()==TopAbs_REVERSED) std::swap(b,c);
                out<<a-1<<","<<b-1<<","<<c-1<<",-1,\n";
                ++count;
            }
            out<<"] } }\n";
        }
        return count ? out.str() : std::string{};
    }
    catch (...) { return {}; }
#else
    (void)bytes;
    return {};
#endif
}


bool ReadStepGeometry(std::string_view bytes, StepGeometry& result)
{
    result = {};
#ifdef LIXTEEN_HAS_OCCT
    if (bytes.empty() || bytes.size() > 64U * 1024U * 1024U ||
        bytes.find("END-ISO-10303-21;") == std::string_view::npos) return false;

    // The importer, footprint LRC and part LRC often read exactly the same file.
    // Never reuse a result solely on a path or timestamp.
    static std::mutex gate;
    static std::string last;
    static StepGeometry previous;
    std::lock_guard lock(gate);
    if (bytes == last) { result = previous; return true; }
    try
    {
        std::istringstream input{std::string(bytes)};
        STEPControl_Reader reader;
        if (reader.ReadStream("part.step", input) != IFSelect_RetDone ||
            reader.TransferRoots() <= 0) return false;
        const auto shape = reader.OneShape();
        if (shape.IsNull() || !TopExp_Explorer(shape, TopAbs_SOLID).More()) return false;

        Bnd_Box bounds;
        BRepBndLib::AddOptimal(shape, bounds, false, false);
        if (bounds.IsVoid() || bounds.IsOpen()) return false;
        auto& lo = result.low;
        auto& hi = result.high;
        bounds.Get(lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(lo[i]) || !std::isfinite(hi[i]) || hi[i] <= lo[i]) return false;
        TopTools_IndexedMapOfShape vertices;
        TopExp::MapShapes(shape, TopAbs_VERTEX, vertices);
        if (vertices.Extent() > 500000) return false;
        for (int i = 1; i <= vertices.Extent(); ++i)
        {
            const auto p = BRep_Tool::Pnt(TopoDS::Vertex(vertices(i)));
            result.vertices.push_back({p.X(), p.Y(), p.Z()});
        }
        if (bytes.size() <= 12U * 1024U * 1024U) { previous = result; last.assign(bytes); }
        return true;
    }
    catch (...) { result = {}; return false; }
#else
    (void) bytes;
    return false;
#endif
}
}
