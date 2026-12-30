#include "header_models.h"
#include "step_geometry.h"
#include "lixteen/library/library_quality_auditor.h"
#include "lixteen/util/str.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace lixteen::library
{
namespace
{
enum class Shape { Supplier, StraightPin, Socket, ElbowSocket, SurfacePin };

struct Header
{
    const char* code;
    const char* mpn;
    int columns;
    Shape shape;
    bool reviewedDrill; // PCB layout callouts in 2026-12-26-connector-drills.md
    double length, width, top, tail;
    double offsetX = 0, offsetY = 0;
    double pitch = 2.54, padRow = 2.54;
};

// Nominal millimetres from the drawings linked in the connector model review.
// The final two optional dimensions describe the pad grid, not the mating end.
constexpr Header headers[] = {
    {"C32713277", "hx pz2.54-2x4p zz", 4, Shape::Supplier, true, 9.96, 5, 8.5, 3},
    {"C492421",   "pz254v-12-8p", 4, Shape::Supplier, true, 10.16, 5, 8.5, 3},
    {"C42431809", "pz2.54-2x4p-h25", 4, Shape::StraightPin, false, 9.96, 5, 8.5, 3},
    {"C32713305", "hx pm2.54-2x4p zc", 4, Shape::Socket, true, 10.66, 5, 8.5, 3.2},
    {"C492399",   "pm254v-12-10p-h85", 5, Shape::Supplier, true, 13.1, 5, 8.5, 3.2, 5.08, -1.27},
    {"C92271",    "ds1023-2*4sf11", 4, Shape::Supplier, true, 10.66, 5, 8.5, 3},
    {"C41427533", "hx pm2.54-2x4p wc", 4, Shape::ElbowSocket, true, 10.66, 5, 5, 3.2},
    {"C42431818", "pz2.54-2x5p-h25", 5, Shape::StraightPin, false, 12.5, 5, 8.5, 3},
    {"C492427",   "pz254v-12-20p", 10, Shape::Supplier, true, 25.4, 5, 8.5, 3},
    {"C492438",   "pz254r-12-20p", 10, Shape::Supplier, true, 25.4, 12.9, 5, 3, 0, -4.06},
    {"C3294483",  "pz200-2-04-s", 4, Shape::Supplier, false, 8, 6.5, 6.3, 0, 0, 0, 2, 4.5},
    {"C2935458",  "pz127vs-12-10-h10-a38", 5, Shape::SurfacePin, false, 6.35, 5.5, 5.5, 0, 0, 0, 1.27, 3.7},
    {"C492422",   "pz254v-12-10p", 5, Shape::Supplier, true, 12.7, 5, 8.5, 3},
    {"C54876740", "pm2.54-2x4pzz-h8.5", 4, Shape::Socket, false, 10.56, 5, 8.5, 3},
};

bool MatchesGrid(const Header& h, std::string_view mod)
{
    const auto a = AuditLibraryItemLrc({}, mod, {}, "connector");
    if (a.dimensions.copper_pad_count != 2*h.columns || a.footprint_pad_count != 2*h.columns)
        return false;
    // Both elbows open towards +Y in board coordinates. A mirrored source has
    // the same unordered grid but must not reuse this orientation.
    if (std::none_of(a.pin_pad_table.begin(), a.pin_pad_table.end(), [&](const auto& p) {
            return p.has_pad && p.pin_number == "1" &&
                   std::abs(p.pad_x_mm + (h.columns-1)*h.pitch*.5) < .015 &&
                   std::abs(p.pad_y_mm - h.padRow*.5) < .015;
        })) return false;
    for (int i = 0; i < h.columns; ++i)
    {
        const auto x = (i - (h.columns - 1) * .5) * h.pitch;
        for (int side : {-1, 1})
        {
            if (std::none_of(a.pin_pad_table.begin(), a.pin_pad_table.end(), [&](const auto& p) {
                    return p.has_pad && std::abs(p.pad_x_mm - x) < .015 &&
                           std::abs(p.pad_y_mm - side*h.padRow*.5) < .015 &&
                           (h.tail > 0 ? p.pad_drill_mm >= .98 : p.pad_drill_mm == 0);
                })) return false;
        }
    }
    return true;
}

// Build the STEP solids and VRML faces from one set of vertices. In a socket,
// the throat is open, with tapered lead-in, a recessed contact and a solder tail.
struct Scene
{
    std::vector<HeaderCell> cells;
    bool elbow = false;

    void block(double x, double y, double z, double w, double d, double h, bool metal,
               double topWidth = 0, double topDepth = 0, double dx = 0, double dy = 0)
    {
        HeaderCell c{};
        c.metal = metal;
        for (int i=0; i<8; ++i)
        {
            const double u = i >= 4 ? 1.0 : 0.0;
            const double xx = x + u*dx + ((i%4 == 1 || i%4 == 2) ? .5 : -.5) *
                              (u && topWidth ? topWidth : w);
            const double yy = y + u*dy + ((i%4 >= 2) ? .5 : -.5) *
                              (u && topDepth ? topDepth : d);
            const double zz = z + u*h;
            // The right-angle mating face points toward positive PCB Y (negative CAD Y).
            c.points[i] = elbow ? std::array<double,3>{xx, -2.73-zz, yy+2.5}
                                : std::array<double,3>{xx, yy, zz};
        }
        cells.push_back(c);
    }

    void socket(const Header& h, double depthMm = 8.5, double leadWidth = .64)
    {
        elbow = h.shape == Shape::ElbowSocket;
        const double span = (h.columns - 1) * h.pitch;
        const double w = h.length;
        block(0,0,0,w,5,.55,false);
        for (int side : {-1,1})
        {
            const double edge = (w - span) * .5;
            // Each side of the lead-in expands from a .90 bore to a 1.48 mm opening.
            for (int j=0; j<=h.columns; ++j)
            {
                const bool outer = j==0 || j==h.columns;
                const double sign = j==0 ? -1 : 1;
                const double x = outer ? sign*(w*.5-(edge-.45)*.5) : -span*.5+(j-.5)*h.pitch;
                const double width = outer ? edge-.45 : h.pitch-.9;
                block(x,side*1.25,.55,width,2.5,depthMm-.95,false);
                block(x,side*1.25,depthMm-.4,width,2.5,.4,false,width-(outer?.29:.58),2.5,outer?sign*.145:0);
            }
            for (int i=0; i<h.columns; ++i)
            {
                const double x = i*h.pitch-span*.5, y = side*1.27;
                for (int wall : {-1,1})
                {
                    const double limit = wall==side ? 1.23 : 1.27;
                    const double depth = limit-.45;
                    const double cy = y + wall*(.45+depth*.5);
                    block(x,cy,.55,.9,depth,depthMm-.95,false);
                    block(x,cy,depthMm-.4,.9,depth,.4,false,1.48,depth-.29,0,wall*.145);
                }
                block(x,y,.55,.78,.78,.3,true);
                for (int jaw : {-1,1})
                    block(x,y+jaw*.384,.85,.57,.11,std::min(4.9,depthMm-1.5),true,.57,.11,0,-jaw*.073);
            }
        }
        const bool bent = elbow;
        elbow = false;
        for (int i=0; i<h.columns; ++i)
        {
            const double x = i*h.pitch-span*.5;
            for (int side : {-1,1})
            {
                const double y = side*1.27;
                const double reach = bent ? 2.5+y : 0;
                block(x,y,-h.tail,.38,.25,.26,true,leadWidth,.4);
                block(x,y,-h.tail+.26,leadWidth,.4,h.tail-.26+reach+(bent?.2:0),true);
                if (bent)
                    block(x,(-2.73+y-.2)*.5,reach-.2,leadWidth,2.73+y-.2,.4,true);
            }
        }
    }

    void header(const Header& h)
    {
        const bool smd = h.shape == Shape::SurfacePin;
        const double thick = smd ? .4 : .64;
        const double bottom = smd ? .7 : 0, shoulder = smd ? 1.7 : 2.5;
        const double depth = smd ? 3.4 : 5.0;
        // Individual housing cells with through slots for the square contacts.
        for (int i=0;i<h.columns;++i)
        {
            const double x=(i-(h.columns-1)*.5)*h.pitch;
            const double left = i==0 ? -h.length*.5 : x-h.pitch*.5;
            const double right = i==h.columns-1 ? h.length*.5 : x+h.pitch*.5;
            for (int side : {-1,1})
            {
                const double y=side*h.pitch*.5, a=thick*.5;
                const double lo = side<0 ? -depth*.5 : 0, hi = side<0 ? 0 : depth*.5;
                block((left+x-a)*.5,(lo+hi)*.5,bottom,x-a-left,hi-lo,shoulder-bottom,false);
                block((right+x+a)*.5,(lo+hi)*.5,bottom,right-x-a,hi-lo,shoulder-bottom,false);
                block(x,(lo+y-a)*.5,bottom,thick,y-a-lo,shoulder-bottom,false);
                block(x,(hi+y+a)*.5,bottom,thick,hi-y-a,shoulder-bottom,false);
                // The heel bends outwards. Its lower face cannot extend back to
                // the inside edge of the vertical post at board level.
                const auto z0 = smd ? .12 : -h.tail+.32;
                block(x,y,z0,thick,thick,h.top-.32-z0,true);
                block(x,y,h.top-.32,thick,thick,.32,true,thick*.51,thick*.51);
                if (smd)
                {
                    block(x,y+side*.06,0,thick,thick-.12,.12,true,thick,thick,0,-side*.06);
                    const double reach = h.width*.5-h.pitch*.5-a;
                    block(x,y+side*(a+reach*.5),0,thick,reach,thick,true);
                }
                else block(x,y,-h.tail,.32,.32,.32,true,thick,thick);
            }
        }
    }

    std::string vrml() const
    {
        std::ostringstream s;
        s.imbue(std::locale::classic());
        s << "#VRML V2.0 utf8\n# ViaLeap mechanical envelope, millimetres / 2.54\n";
        for (const auto& c : cells)
        {
            s << "Shape { appearance Appearance { material Material { diffuseColor "
              << (c.metal ? "0.91 0.66 0.22" : "0.12 0.14 0.17")
              << " } } geometry IndexedFaceSet { coord Coordinate {\npoint [\n";
            for (const auto& p : c.points) s << p[0]/2.54 << " " << p[1]/2.54 << " " << p[2]/2.54 << ",\n";
            s << "] } coordIndex [0 3 2 1 -1 4 5 6 7 -1 0 1 5 4 -1 2 3 7 6 -1 3 0 4 7 -1 1 2 6 5 -1] } }\n";
        }
        return s.str();
    }
};
} // namespace

HeaderSeriesDimensions HeaderDimensions(HeaderProfile profile, int positions)
{
    if (positions < 2 || positions > 40) return {};
    // XFCN PZ254V-12-XX A1: B = P*N, A = P*(N-1). The B27 and A28 table
    // entries conflict with both callouts. Derive both from integer microns.
    const int pitch = 2540;
    const double span = (positions-1)*pitch/1000.0;
    const double length = positions*pitch/1000.0;
    switch (profile)
    {
    // HX PZ2.54-2xNP ZZ: housing B-0.20. DS1023 double row S,
    // height code 1: 8.50 above the board, 3.00 tail, 0.60 x 0.40 contact.
    case HeaderProfile::ShortBodyPin:    return {span, length-.20, 8.5, 3.0};
    case HeaderProfile::ShortTailSocket: return {span, length+.50, 8.5, 3.0};
    case HeaderProfile::Pin:         return {span, length,      8.5, 3.0};
    case HeaderProfile::Socket:      return {span, length+.40,  8.5, 3.2}; // PM254V-12-XX-H85
    case HeaderProfile::LowSocket:   return {span, length+.50,  5.0, 3.3}; // DS1023, double, S, height 2
    case HeaderProfile::ElbowSocket: return {span, length+.50,  5.0, 3.2}; // HX PM2.54-2xNP WC
    }
    return {};
}

bool BuildHeaderAssembly(HeaderProfile profile, int positions, std::string_view name,
                         std::string& step, std::string& wrl)
{
    step.clear();
    wrl.clear();
    const auto dims = HeaderDimensions(profile,positions);
    if (!dims.span) return false;
    const bool elbow = profile == HeaderProfile::ElbowSocket;
    const bool pin = profile == HeaderProfile::Pin || profile == HeaderProfile::ShortBodyPin;
    const Header h{"","",positions,elbow ? Shape::ElbowSocket :
                   pin ? Shape::StraightPin : Shape::Socket,
                   false,dims.length,5,dims.above,dims.below};
    Scene scene;
    if (pin) scene.header(h);
    else if (profile == HeaderProfile::ShortTailSocket) scene.socket(h,8.5,.60);
    else if (profile == HeaderProfile::LowSocket) scene.socket(h,5,.60);
    else scene.socket(h);
    // Clockwise from CAD XY to the library's pin-1 top-left convention.
    for (auto& cell : scene.cells)
        for (auto& p : cell.points)
            p = {p[1],-p[0],p[2]};
    step = WriteHeaderStep(name,scene.cells);
    wrl = scene.vrml();
    return !step.empty() && !wrl.empty();
}

HeaderDrillReview ReviewHeaderDrills(const LcscFetchedComponent& part, std::string& mod)
{
    const auto it = std::find_if(std::begin(headers), std::end(headers),
        [&](const auto& h) { return h.reviewedDrill && part.lcsc_part == h.code; });
    if (it == std::end(headers)) return {};

    const HeaderDrillReview changedSource{
        part.lcsc_part + " 型号、孔阵或孔型与已核规格书不一致，需重新核对后导入", {}};
    if (lixteen::util::ToLowerAscii(part.mpn) != it->mpn) return changedSource;
    const auto a = AuditLibraryItemLrc({}, mod, {}, "connector");
    const int count = it->columns * 2;
    if (a.footprint_pad_count != count || a.dimensions.copper_pad_count != count ||
        a.pin_pad_table.size() != static_cast<std::size_t>(count)) return changedSource;

    // The nine reviewed drawings use the same nominal circular PCB hole. The
    // supplier data has a 1.10 mm PTH. Do not infer tooling or plating allowances.
    for (int i = 0; i < count; ++i)
    {
        const auto id = std::to_string(i + 1);
        const auto pad = std::find_if(a.pin_pad_table.begin(), a.pin_pad_table.end(),
            [&](const auto& p) { return p.has_pad && p.pin_number == id; });
        const double x = (i / 2 - (it->columns - 1) * .5) * it->pitch;
        const double y = (i % 2 == 0 ? .5 : -.5) * it->padRow;
        if (pad == a.pin_pad_table.end() || std::abs(pad->pad_x_mm - x) > .015 ||
            std::abs(pad->pad_y_mm - y) > .015 ||
            std::min(pad->pad_w_mm, pad->pad_h_mm) < 1.57) return changedSource;
    }

    // Both converter and DFM sanitizer emit one complete pad per line. Accept
    // only their known PTH dialect. Never touch strings, NPTHs, slots or offsets.
    constexpr std::string_view oldHole = "(drill 1.1)";
    constexpr std::string_view pcbHole = "(drill 1.02)";
    std::vector<std::size_t> holes;
    int matched = 0;
    for (std::size_t begin = 0; begin < mod.size(); )
    {
        const auto end = mod.find('\n',begin);
        auto line = std::string_view(mod).substr(begin,end-begin);
        begin = end == std::string::npos ? mod.size() : end + 1;
        const auto padPos = line.find_first_not_of(" \t");
        if (padPos == std::string_view::npos || !line.substr(padPos).starts_with("(pad \"")) continue;
        const auto hole = line.find("(drill ");
        if (hole == std::string_view::npos || line.find("(drill ",hole+1) != std::string_view::npos ||
            line.find("\" thru_hole ") >= hole || line.find("(layers \"*.Cu\" \"*.Mask\")") == std::string_view::npos)
            return changedSource;
        if (line.substr(hole).starts_with(oldHole))
            holes.push_back(static_cast<std::size_t>(line.data()-mod.data()) + hole);
        else if (!line.substr(hole).starts_with(pcbHole))
            return changedSource;
        ++matched;
    }
    if (matched != count || (!holes.empty() && holes.size() != static_cast<std::size_t>(count)))
        return changedSource;
    for (auto pos = holes.rbegin(); pos != holes.rend(); ++pos)
        mod.replace(*pos,oldHole.size(),pcbHole);
    return {{}, holes.empty() ? "原厂推荐孔径 Ø1.02 mm" : "按原厂图修正孔径 Ø1.10 → Ø1.02 mm"};
}

bool ApplyHeaderModel(LcscFetchedComponent& part, std::string_view rawMod)
{
    const auto mpn = lixteen::util::ToLowerAscii(part.mpn);
    const auto it = std::find_if(std::begin(headers), std::end(headers),
        [&](const auto& h){return h.code==part.lcsc_part && h.mpn==mpn;});
    if (it == std::end(headers) || !MatchesGrid(*it,rawMod)) return false;
    const auto& h = *it;
    if (h.shape != Shape::Supplier)
    {
        // A vendor model keeps its own transform. Drawing-specific offsets only
        // apply to the generated fallback, never to a supplier STEP or OBJ.
        if (!part.model_3d_step_text.empty() || !part.model_3d_wrl_text.empty()) return false;
        Scene scene;
        if (h.shape == Shape::Socket || h.shape == Shape::ElbowSocket) scene.socket(h);
        else scene.header(h);
        part.model_3d_step_text = WriteHeaderStep("VL_DRAWING_" + part.lcsc_part,scene.cells);
        part.model_3d_wrl_text = scene.vrml();
        part.model_height_mm = h.top;
        if (!part.specs.empty()) part.specs += " | ";
        part.specs += "按原厂图重建的装配模型";
        if (h.shape == Shape::SurfacePin) part.specs += "（不含可拆吸取帽）";
    }
    else
    {
        StepGeometry g;
        if (!ReadStepGeometry(part.model_3d_step_text,g)) return false;
        const double centerY = part.lcsc_part == "C492438" ? -4.86 : 0;
        if (std::abs((g.high[1]+g.low[1])*.5+h.offsetY-centerY) > .035 ||
            std::abs(g.high[0]-g.low[0]-h.length) > .41 ||
            std::abs(g.high[1]-g.low[1]-h.width) > .16 ||
            std::abs(g.high[2]-h.top) > .21 || std::abs(g.low[2]+h.tail) > .26 ||
            std::abs((g.high[0]+g.low[0])*.5+h.offsetX) > .035) return false;
        part.model_height_mm = std::round(g.high[2] * 1000.0) / 1000.0;
    }
    part.model_offset_x_mm = h.offsetX;
    part.model_offset_y_mm = h.offsetY;
    part.model_offset_z_mm = 0;
    part.model_rot_x_deg = part.model_rot_y_deg = part.model_rot_z_deg = 0;
    return true;
}
}
