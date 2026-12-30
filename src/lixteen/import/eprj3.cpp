#include "lixteen/import/eprj3.h"
#include "lixteen/fab/fab_exporter.h"
#include "lixteen/util/fs.h"

#ifdef LIXTEEN_USE_KICAD_JSON_COMMON
#include <json_common.h>
#else
#include <nlohmann/json.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

namespace lixteen::import
{
namespace
{
namespace fs = std::filesystem;
using Json = nlohmann::json;
using lixteen::util::PathFromUtf8;
using lixteen::util::PathToUtf8;

void Require(bool ok, const std::string& message)
{
    if (!ok)
        throw std::runtime_error(message);
}

std::string Text(const Json& b, const char* key)
{
    auto it = b.find(key);
    if (it == b.end() || it->is_null())
        return {};
    return it->is_string() ? it->get<std::string>() : it->dump();
}

int Flag(const Json& b, const char* key)
{
    auto it = b.find(key);
    return it != b.end() && (*it == true || *it == 1);
}

Json ReadProfile(const fs::path& path)
{
    Require(fs::file_size(path) <= 16 * 1024 * 1024, "工程清单过大");
    std::ifstream file(path, std::ios::binary);
    const auto root = Json::parse(file);
    Require(root.value("format", "") == "folder", "不支持的工程存储格式");
    auto profile = root.at("profile");
    Require(profile.is_object(), "缺少工程目录 profile");
    for (auto name : {"schematics", "sheets", "pcbs"})
    {
        if (!profile.contains(name))
            profile[name] = Json::object();
        Require(profile.at(name).is_object() && profile.at(name).size() <= 4096, "工程目录无效");
    }
    Require(!profile.at("sheets").empty() || !profile.at("pcbs").empty(), "工程没有声明图纸或 PCB");
    return profile;
}

std::string SafeId(const std::string& id)
{
    Require(!id.empty() && id.size() <= 128 &&
            id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") ==
                std::string::npos, "文档 ID 无效");
    return id;
}

fs::path MemberName(const std::string& name)
{
    Require(!name.empty() && name != "." && name != ".." && name.back() != '.' && name.back() != ' ' &&
            name.find_first_of("\\/:<>|?*\"") == std::string::npos &&
            std::none_of(name.begin(), name.end(), [](unsigned char c){ return c < 32; }),
            "无效的工程成员名 " + name);
    return PathFromUtf8(name);
}

struct Object
{
    std::string type, id;
    Json body;
};

struct Document
{
    std::string kind, uuid;
    Json header, meta, canvas;
    std::vector<Object> objects;
    std::map<std::pair<std::string, std::string>, std::size_t> positions;

    // Each stream is a snapshot with possible tombstones. Only the final
    // occurrence of a typed ID is live. Preserve order for multipart symbols.
    void put(std::string type, std::string id, Json body)
    {
        if (!id.empty())
        {
            auto [it, fresh] = positions.emplace(std::make_pair(type, id), objects.size());
            if (!fresh)
            {
                objects[it->second].type.clear();
                it->second = objects.size();
            }
        }
        objects.push_back({body.is_null() ? "" : std::move(type), std::move(id), std::move(body)});
    }
};

// In v3 a label belongs to a WIRE by ID. The target schematic also treats
// its anchor as a junction. At a crossing, move only the label along its own
// segment; the source wire geometry and all terminal positions stay intact.
struct WireIndex
{
    struct Segment
    {
        std::string owner;
        double x1,y1,x2,y2;

        bool contains(double x, double y) const
        {
            return x >= std::min(x1,x2) && x <= std::max(x1,x2) &&
                   y >= std::min(y1,y2) && y <= std::max(y1,y2) &&
                   std::abs((x2-x1)*(y-y1) - (y2-y1)*(x-x1)) < 1e-7;
        }
    };
    std::map<double,std::vector<Segment>> vertical, horizontal;
    std::vector<Segment> diagonal;

    void add(const std::string& owner, const Json& coords)
    {
        Segment s{owner,coords.at(0),coords.at(1),coords.at(2),coords.at(3)};
        if (s.x1 == s.x2)
            vertical[s.x1].push_back(s);
        else if (s.y1 == s.y2)
            horizontal[s.y1].push_back(s);
        else
            diagonal.push_back(s);
    }

    bool overlaps(const std::string& owner, double x, double y) const
    {
        const auto hit = [&](const auto& lines) {
            return std::any_of(lines.begin(),lines.end(),[&](const auto& s) {
                return owner != s.owner && s.contains(x,y);
            });
        };
        const auto v = vertical.find(x);
        const auto h = horizontal.find(y);
        return (v != vertical.end() && hit(v->second)) ||
               (h != horizontal.end() && hit(h->second)) || hit(diagonal);
    }

    bool anchor(Json& attr, const Json& segments) const
    {
        const auto owner = attr.at(2).get<std::string>();
        const bool hasPosition = attr.at(7).is_number() && attr.at(8).is_number();
        const double x = hasPosition ? attr.at(7) : segments.at(0).at(0);
        const double y = hasPosition ? attr.at(8) : segments.at(0).at(1);
        double dist = std::numeric_limits<double>::infinity();
        double px = 0, py = 0;
        for (const auto& line : segments)
        {
            const double x1 = line.at(0), y1 = line.at(1), dx = line.at(2).get<double>() - x1;
            const double dy = line.at(3).get<double>() - y1, lengthSq = dx*dx + dy*dy;
            if (!lengthSq)
                continue;
            const double t = std::clamp(((x-x1)*dx+(y-y1)*dy)/lengthSq,0.0,1.0);
            const double nx = x1+t*dx, ny = y1+t*dy;
            const double d = std::hypot(x-nx,y-ny);
            if (d < dist)
            {
                px = nx;
                py = ny;
                dist = d;
            }
        }
        Require(std::isfinite(dist), "网络标签缺少有效导线 " + owner);
        if (!overlaps(owner,px,py))
        {
            if (!hasPosition)
            {
                attr[7] = px;
                attr[8] = py;
            }
            return false;
        }
        // Prefer the nearest free 50 mil step. Also try exact segment ends
        // and midpoints for short and off-grid segments.
        dist = std::numeric_limits<double>::infinity();
        for (const auto& line : segments)
        {
            const double x1 = line.at(0), y1 = line.at(1), dx = line.at(2).get<double>() - x1;
            const double dy = line.at(3).get<double>() - y1, len = std::hypot(dx,dy);
            if (!len)
                continue;
            const double t = ((px-x1)*dx + (py-y1)*dy)/(len*len);
            for (double u : {t-5/len,t+5/len,0.0,1.0,0.5,0.25,0.75})
            {
                if (u < 0 || u > 1)
                    continue;
                const double nx = x1+u*dx, ny = y1+u*dy;
                const double d = std::hypot(nx-px,ny-py);
                if (d < dist && !overlaps(owner,nx,ny))
                {
                    attr[7] = nx;
                    attr[8] = ny;
                    dist = d;
                }
            }
        }
        Require(std::isfinite(dist), "网络标签没有独立的落点 " + owner);
        return true;
    }
};

struct Converter
{
    fs::path root;
    std::stop_token stop;
    std::uintmax_t bytes = 0;
    std::size_t records = 0;
    int movedLabels = 0;
    std::map<std::string, int> omitted;
    std::map<std::pair<std::string, std::string>, Document> docs;
    Json project = Json::object();
    std::vector<std::pair<std::string, std::string>> files;

    void read(const fs::path& rel, const std::string& expected, const std::string& uuid)
    {
        const auto path = fs::weakly_canonical(root / rel);
        const auto local = path.lexically_relative(root);
        Require(!local.empty() && !local.is_absolute() && *local.begin() != "..", "工程成员越出目录");
        const auto label = PathToUtf8(rel);
        Require(fs::is_regular_file(path), "缺少工程成员 " + label + "，请保留原工程完整目录");
        const auto size = fs::file_size(path);
        Require(size <= 256 * 1024 * 1024 - bytes, "工程成员合计超过 256 MiB");
        bytes += size;
        std::ifstream file(path, std::ios::binary);
        Document* current = nullptr;
        std::string line;
        unsigned number = 0;
        bool found = false;
        try
        {
            while (std::getline(file, line))
            {
                ++number;
                Require(!stop.stop_requested(), "已取消导入");
                Require(++records <= 1500000 && line.size() <= 32 * 1024 * 1024, "记录过多或单条记录过大");
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                    line.pop_back();
                if (line.empty())
                    continue;
                auto split = line.find("||");
                Require(split != std::string::npos, "缺少记录分隔符");
                auto h = Json::parse(line.begin(), line.begin() + split);
                if (line.size() > split + 2 && line.back() == '|')
                    line.pop_back();
                const auto type = h.at("type").get<std::string>();
                Json b = line.size() == split + 2 ? Json(nullptr) :
                         Json::parse(line.begin() + split + 2, line.end());
                if (type == "DOCHEAD")
                {
                    const auto kind = Text(b, "docType");
                    const auto id = SafeId(Text(b, "uuid"));
                    if (kind == "SCH_PAGE" || kind == "PCB")
                    {
                        Require(!found && kind == expected && id == uuid, "文档类型或 UUID 与清单不符");
                        found = true;
                    }
                    auto& doc = docs[{kind, id}];
                    if (!doc.kind.empty())
                    {
                        Require(doc.header.value("version", "") == b.value("version", ""),
                                "同一资源存在冲突版本 " + id);
                        doc = Document{};
                    }
                    doc.kind = kind;
                    doc.uuid = id;
                    doc.header = std::move(b);
                    current = &doc;
                    continue;
                }
                Require(current != nullptr, "缺少 DOCHEAD");
                if (type == "META")
                    current->meta = std::move(b);
                else if (type == "CANVAS")
                    current->canvas = std::move(b);
                else
                    current->put(type, Text(h, "id"), std::move(b));
            }
            Require(file.eof() && found, "无法读取清单声明的文档 " + uuid);
        }
        catch (const std::exception& ex)
        {
            throw std::runtime_error(label + " #" + std::to_string(number) + " " + ex.what());
        }
    }

    // The native Pro plugins consume positional JSON lines. Keep coordinates
    // in EasyEDA units; the plugins perform mirroring, angle and unit conversion.
    Json schematicRow(const Object& row, const std::map<std::string, Json>& wires)
    {
        const auto& [t, id, b] = row;
        if (t == "PART")
            return {t, id};
        if (t == "ATTR")
            return {t, id, Text(b,"parentId") == Text(b,"partId") ? "" : Text(b,"parentId"), Text(b,"key"), Text(b,"value"), Flag(b,"keyVisible"),
                    Flag(b,"valueVisible"), b.at("x"), b.at("y"), b.value("rotation",Json(nullptr)), ""};
        if (t == "PIN")
            return {t, id, 0, 0, b.at("x"), b.at("y"), b.at("length"), b.at("rotation"), 0,
                    Text(b,"pinShape") == "INVERTED" ? 2 : 0};
        if (t == "COMPONENT")
            return {t, id, b.at("partId"), b.at("x"), b.at("y"), b.at("rotation"),
                    Flag(b,"isMirror"), b.value("attrs",Json::object()), 0};
        if (t == "WIRE")
        {
            Require(wires.contains(id), "导线缺少对应线段 " + id);
            return {t, id, wires.at(id), ""};
        }
        if (t == "LINE")
        {
            if (!Text(b,"lineGroup").empty())
                return nullptr;
            return {"POLY", id, {b.at("startX"),b.at("startY"),b.at("endX"),b.at("endY")}, 0, ""};
        }
        if (t == "POLY")
        {
            Json points = Json::array();
            for (const auto& p : b.at("points"))
            {
                points.push_back(p.at("x"));
                points.push_back(p.at("y"));
            }
            return {t, id, points, Flag(b,"closed"), ""};
        }
        if (t == "RECT")
            return {t,id,b.at("dotX1"),b.at("dotY1"),b.at("dotX2"),b.at("dotY2"),0,0,0,""};
        if (t == "CIRCLE")
            return {t,id,b.at("centerX"),b.at("centerY"),b.at("radius"),""};
        if (t == "ELLIPSE" && std::abs(b.at("radiusX").get<double>()) == std::abs(b.at("radiusY").get<double>()))
            return {"CIRCLE",id,b.at("centerX"),b.at("centerY"),std::abs(b.at("radiusX").get<double>()),""};
        if (t == "ARC")
            return {t,id,b.at("startX"),b.at("startY"),b.at("referX"),b.at("referY"),
                    b.at("endX"),b.at("endY"),""};
        if (t == "TEXT")
            return {t,id,b.at("x"),b.at("y"),b.at("rotation"),Text(b,"value"),""};
        ++omitted[t];
        return nullptr;
    }

    Json boardRow(const Object& row)
    {
        const auto& [t, id, b] = row;
        const auto layer = b.value("layerId", 0);
        const auto net = Text(b,"netName");
        if (t == "RULE" && Text(b,"ruleState") == "DEFAULT")
        {
            // Only forward defaults with a matching native representation.
            // Keep layer-specific matrices and unsupported selectors diagnosed.
            const auto key = Json::parse(id);
            const auto& ctx = b.at("ruleContext");
            const auto unit = Text(ctx,"unit");
            if (key.at(1) == "SAFE" && ctx.contains("safeSpacing"))
            {
                const auto& layers = ctx.at("safeSpacing");
                if (layers.size() == 1 && Flag(layers.front(),"isOpen"))
                {
                    ++omitted["SAFE_MATRIX"];
                    return {"RULE","1",key.at(2),1,{unit,layers.front().at("content")}};
                }
            }
            if (key.at(1) == "TRACK" && ctx.contains("track") && Flag(ctx.at("track"),"isOpen"))
            {
                const auto& layers = ctx.at("track").at("content");
                if (!layers.empty() && std::all_of(layers.begin(), layers.end(), [&](const auto& style) {
                    return style.at("stroMin") == layers.front().at("stroMin") &&
                           style.at("stroDef") == layers.front().at("stroDef") &&
                           style.at("stroMax") == layers.front().at("stroMax");
                }))
                {
                    const auto& style = layers.front();
                    return {"RULE","3",key.at(2),1,{unit,style.at("stroMin"),style.at("stroDef"),style.at("stroMax")}};
                }
            }
            if (key.at(1) == "RADIUS" && ctx.contains("minRadius") && ctx.contains("maxInner"))
                return {"RULE","4",key.at(2),1,{unit,ctx.at("minRadius"),ctx.at("defRadius"),
                        ctx.at("maxRadius"),ctx.at("minInner"),ctx.at("defInner"),ctx.at("maxInner")}};
        }
        if (t == "LAYER")
            return {t,layer,b.at("layerType"),b.at("layerName"),Flag(b,"use")};
        if (t == "NET" || t == "PAD_NET")
        {
            auto key = Json::parse(id);
            Require(key.is_array() && key.at(0) == t, "无效的网络索引");
            if (t == "NET")
                return {t,key.at(1)};
            return {t,key.at(1),key.at(2),Text(b,"padNet")};
        }
        if (t == "COMPONENT")
            return {t,id,0,layer,b.at("x"),b.at("y"),b.at("angle"),b.value("attrs",Json::object())};
        if (t == "ATTR")
            return {t,id,0,Text(b,"parentId"),layer,b.at("x"),b.at("y"),Text(b,"key"),Text(b,"value"),
                    Flag(b,"keyVisible"),Flag(b,"valueVisible"),Text(b,"fontFamily"),b.at("fontSize"),
                    b.at("strokeWidth"),Flag(b,"bold"),Flag(b,"italic"),0,b.at("angle"),Flag(b,"reverse")};
        if (t == "STRING")
            return {t,id,0,layer,b.at("x"),b.at("y"),Text(b,"text"),Text(b,"fontFamily"),b.at("fontSize"),
                    b.at("strokeWidth"),Flag(b,"bold"),Flag(b,"italic"),0,b.at("angle"),
                    Flag(b,"reverse"),0,Flag(b,"mirror")};
        if (t == "PAD")
        {
            const auto& p = b.at("defaultPad");
            const auto shape = Text(p,"padType");
            Require(shape == "RECT" || shape == "ELLIPSE" || shape == "OVAL",
                    "不支持的焊盘形状 " + shape + " (" + id + ")");
            Json drill = nullptr;
            if (b.contains("hole") && b.at("hole").is_object())
            {
                const auto& h = b.at("hole");
                if (h.value("width",0.0) > 0)
                    drill = {h.at("holeType"),h.at("width"),h.at("height")};
            }
            if (b.contains("specialPad") && !b.at("specialPad").empty())
                ++omitted["specialPad"];
            return {t,id,0,net,layer,Text(b,"num"),b.at("centerX"),b.at("centerY"),b.at("padAngle"),drill,
                    {shape,p.at("width"),p.at("height"),p.value("radius",0.0)},nullptr,
                    b.value("padOffsetX",0.0),b.value("padOffsetY",0.0),b.value("relativeAngle",Json(nullptr))};
        }
        if (t == "VIA")
            return {t,id,0,net,0,b.at("centerX"),b.at("centerY"),b.at("holeDiameter"),b.at("viaDiameter")};
        if (t == "LINE" || t == "ARC")
        {
            Json track = {t,id,0,net,layer,b.at("startX"),b.at("startY"),b.at("endX"),b.at("endY")};
            if (t == "ARC")
                track.push_back(b.at("angle"));
            track.push_back(b.at("width"));
            return track;
        }
        if (t == "POLY")
            return {t,id,0,net,layer,b.at("width"),b.at("path")};
        if (t == "FILL")
            return {t,id,0,net,layer,b.at("width"),0,b.at("path")};
        if (t == "POUR")
            return {t,id,0,net,layer,b.at("width"),Text(b,"name"),b.at("order"),b.at("path")};
        ++omitted[t];
        return nullptr;
    }

    // A Pro short marker is an explicit two-terminal bridge. It has no
    // designator or package. Preserve its actual transformed endpoints instead
    // of generating an unassigned BOM component. Never infer a short by name.
    Json shortWire(const Object& row, const Document& symbol)
    {
        const auto& body = row.body;
        const auto rotation = body.at("rotation").get<double>();
        Require(std::fmod(rotation,90.0) == 0, "不支持的短接标识旋转 " + row.id);
        int turns = static_cast<int>(std::fmod(rotation,360.0) / 90.0);
        Json segment = Json::array();
        for (const auto& pin : symbol.objects)
        {
            if (pin.type != "PIN")
                continue;
            double x = pin.body.at("x").get<double>();
            double y = pin.body.at("y").get<double>();
            for (int i = 0; i < (turns + 4) % 4; ++i)
            {
                std::swap(x,y);
                x = -x;
            }
            if (Flag(body,"isMirror"))
                x = -x;
            segment.push_back(body.at("x").get<double>() + x);
            segment.push_back(body.at("y").get<double>() + y);
        }
        Require(segment.size() == 4, "短接标识必须有两个端点 " + row.id);
        return {"WIRE", row.id, Json::array({segment}), ""};
    }

    std::string emit(const Document& doc)
    {
        const auto& kind = doc.kind;
        const bool sch = kind == "SYMBOL" || kind == "SCH_PAGE";
        Json head = {{"uuid", doc.uuid}, {"title",Text(doc.meta,"title")},
                     {"version",Text(doc.header,"version")}, {"symbolType",doc.meta.value("docType",2)}};
        if (doc.canvas.is_object())
        {
            head["originX"] = doc.canvas.value("originX",0.0);
            head["originY"] = doc.canvas.value("originY",0.0);
        }
        std::string output = Json::array({"DOCTYPE",kind}).dump() + "\n" +
                             Json::array({"HEAD",head}).dump() + "\n";
        std::map<std::string, Json> wires;
        std::map<std::string, std::map<std::string, std::string>> attrs;
        for (const auto& [t,id,b] : doc.objects)
        {
            if (sch && t == "LINE" && !Text(b,"lineGroup").empty())
            {
                const auto group = Text(b,"lineGroup");
                const auto it = doc.positions.find({"WIRE", group});
                Require(it != doc.positions.end() && doc.objects[it->second].type == "WIRE",
                        "线段缺少导线组 " + group);
                wires[group].push_back(Json::array({b.at("startX"),b.at("startY"),b.at("endX"),b.at("endY")}));
            }
            if (t == "ATTR")
                attrs[Text(b,"parentId")][Text(b,"key")] = Text(b,"value");
        }
        WireIndex index;
        for (const auto& [id,segments] : wires)
            for (const auto& segment : segments)
                index.add(id,segment);
        for (const auto& row : doc.objects)
        {
            if (row.type.empty() || row.type == "ELE_PLACEHOLDER")
                continue;
            if (kind == "FOOTPRINT" && row.type.starts_with("RULE"))
            {
                ++omitted[row.type];
                continue;
            }
            if (row.type == "COMPONENT")
            {
                auto& own = attrs[row.id];
                auto dev = docs.find({"DEVICE",own["Device"]});
                Require(dev != docs.end(), "器件定义缺失 " + row.id);
                const char* key = sch ? "Symbol" : "Footprint";
                const auto link = own[key].empty() ? Text(dev->second.meta.at("attributes"),key) : own[key];
                const auto resource = docs.find({sch ? "SYMBOL" : "FOOTPRINT",link});
                Require(resource != docs.end(), "器件资源缺失 " + row.id + " " + key);
                if (sch && own["Designator"].empty() && own["Footprint"].empty())
                {
                    const int type = resource->second.meta.value("docType",2);
                    if (type == 22)
                    {
                        output += shortWire(row,resource->second).dump() + "\n";
                        continue;
                    }
                    if (type == 20)
                    {
                        ++omitted["DRAWING_FRAME"];
                        continue;
                    }
                }
            }
            auto line = sch ? schematicRow(row,wires) : boardRow(row);
            if (!line.is_null())
            {
                if (sch && row.type == "ATTR" && line.at(3) == "NET" && line.at(6) == 1 &&
                    line.at(4) != "" && wires.contains(Text(row.body,"parentId")) &&
                    index.anchor(line,wires.at(Text(row.body,"parentId"))))
                    ++movedLabels;
                output += line.dump();
                output += '\n';
            }
        }
        // ParseJsonLines treats a trailing empty record as JSON null.
        output.pop_back();
        return output;
    }

    void convert(const Json& profile, bool sch, bool pcb)
    {
        for (auto name : {"schematics","boards","pcbs","devices","symbols","footprints"})
            project[name] = Json::object();

        std::map<std::string, std::string> members;
        if (sch)
        {
            std::vector<std::pair<int,std::string>> sheets;
            for (const auto& [id,sheet] : profile.at("sheets").items())
                sheets.emplace_back(sheet.value("zIndex",0), SafeId(id));
            std::sort(sheets.begin(),sheets.end());
            for (const auto& entry : sheets)
            {
                const auto& id = entry.second;
                const auto& sheet = profile.at("sheets").at(id);
                const auto sid = SafeId(Text(sheet,"schematic_uuid"));
                const auto& parent = profile.at("schematics").at(sid);
                const auto name = Text(parent,"name"), title = Text(sheet,"title");
                auto& schematic = project["schematics"][sid];
                schematic["name"] = name;
                auto& pages = schematic["sheets"];
                const int n = static_cast<int>(pages.size()) + 1;
                pages.push_back(Json{{"id",n},{"name",title},{"uuid",id}});
                project["boards"][Text(parent,"board")]["schematic"] = sid;
                members[id] = "SHEET/" + sid + "/" + std::to_string(n) + ".esch";
                read("sch" / MemberName(name) / MemberName(title + ".esch2"),"SCH_PAGE",id);
            }
        }
        if (pcb)
        {
            for (const auto& [key,board] : profile.at("pcbs").items())
            {
                const auto id = SafeId(key);
                const auto title = Text(board,"title");
                project["pcbs"][id] = title;
                project["boards"][Text(board,"board")]["pcb"] = id;
                read("pcb" / MemberName(title + ".epcb2"),"PCB",id);
            }
        }
        Require(project["pcbs"].size() <= 1 && project["schematics"].size() <= 1 &&
                project["boards"].size() <= 1, "工程含多组图纸或 PCB，请按板分别导出后导入");
        Require(!members.empty() || !project["pcbs"].empty(), "所选导入范围没有对应文档");
        files.emplace_back("project.json","");
        for (const auto& [key,doc] : docs)
        {
            Require(!stop.stop_requested(), "已取消导入");
            const auto& [kind,id] = key;
            if (kind == "SYMBOL" || kind == "FOOTPRINT" || kind == "DEVICE")
            {
                const auto table = kind == "SYMBOL" ? "symbols" : kind == "FOOTPRINT" ? "footprints" : "devices";
                auto& item = project[table][id];
                item["title"] = Text(doc.meta,"title");
                item["source"] = Text(doc.meta,"source");
                item["version"] = Text(doc.header,"version");
                item["type"] = doc.meta.value("docType",kind == "SYMBOL" ? 2 : 4);
                item["description"] = Text(doc.meta,"description");
                if (kind == "DEVICE")
                    item["attributes"] = doc.meta.at("attributes");
                else
                    files.emplace_back(kind + "/" + id + (kind == "SYMBOL" ? ".esym" : ".efoo"),emit(doc));
            }
            else if (kind == "SCH_PAGE")
                files.emplace_back(members.at(id),emit(doc));
            else if (kind == "PCB")
                files.emplace_back("PCB/" + id + ".epcb",emit(doc));
            else
                ++omitted[kind];
        }
        files.front().second = project.dump();
    }
};
} // namespace

ProFolderResult InspectProFolder(const fs::path& manifest)
{
    ProFolderResult result;
    try
    {
        const auto profile = ReadProfile(manifest);
        result.schematic = !profile.at("sheets").empty();
        result.pcb = !profile.at("pcbs").empty();
    }
    catch (const std::exception& ex)
    {
        result.error = ex.what();
    }
    return result;
}

ProFolderResult ConvertProFolder(const fs::path& manifest, const fs::path& archive,
                                 bool schematic, bool pcb, std::stop_token stop)
{
    ProFolderResult result;
    try
    {
        Converter converter;
        converter.root = fs::canonical(fs::absolute(manifest).parent_path());
        converter.stop = stop;
        converter.convert(ReadProfile(manifest), schematic, pcb);
        Require(!fs::exists(archive), "临时工程包已存在");
        if (!fab::WriteZipArchive(archive,converter.files,&result.error))
        {
            if (result.error.empty())
                result.error = "生成临时工程包失败";
            return result;
        }
        result.schematic = !converter.project["schematics"].empty();
        result.pcb = !converter.project["pcbs"].empty();
        if (converter.movedLabels)
            result.warnings.push_back("已沿所属导线避开交叉点的网络标签 " +
                                      std::to_string(converter.movedLabels) + " 个，请核对标注位置");
        if (!converter.omitted.empty())
        {
            std::string detail = "以下对象未完整转换，请复核规则、样式、3D 并重新铺铜";
            for (const auto& [name,count] : converter.omitted)
                detail += "  " + name + " × " + std::to_string(count);
            result.warnings.push_back(std::move(detail));
        }
    }
    catch (const std::exception& ex)
    {
        result.error = ex.what();
    }
    return result;
}
} // namespace lixteen::import
