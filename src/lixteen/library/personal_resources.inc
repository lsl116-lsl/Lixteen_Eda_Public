// Included in library_certification.cpp to share the exact same definition reader,
// immutable snapshot checks, SQLite statements and transaction lock used by review.
namespace
{
bool publishPersonalFile(const fs::path& root,const fs::path& path,const std::string& bytes,bool reuse)
{
    if (bytes.empty() || root.empty() || !root.is_absolute() || !util::IsPathWithinDir(path,root)) return false;
    std::error_code ec;
    for (auto folder=path;folder!=root;folder=folder.parent_path())
    {
        if (folder==folder.parent_path() || fs::is_symlink(folder,ec)) return false;
    }
    if (fs::exists(path,ec)) return reuse && contents(path)==bytes;
    fs::create_directories(path.parent_path(),ec);
    if (ec) return false;
    static std::atomic<unsigned> next{0};
    const auto tmp=path.parent_path()/(".copy-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
                                       +"-"+std::to_string(++next));
    std::ofstream stream(tmp,std::ios::binary);
    stream.write(bytes.data(),std::streamsize(bytes.size()));
    stream.close();
    // Never replace a file concurrently created by the user or another process.
    if (stream) fs::copy_file(tmp,path,fs::copy_options::none,ec);
    const bool ok=stream && !ec;
    fs::remove(tmp,ec);
    return (ok || reuse) && contents(path)==bytes;
}

bool sameResourceTarget(const PartRecord& now,const PartRecord& prior)
{
    return now.part_id==prior.part_id && now.symbol_lib_id==prior.symbol_lib_id &&
           now.footprint_id==prior.footprint_id && now.mpn==prior.mpn &&
           now.manufacturer==prior.manufacturer && now.lcsc_part==prior.lcsc_part;
}

fs::path personalModelFile(const fs::path& root,const std::string& digest)
{
    if (digest.size()!=64 || digest.find_first_not_of("0123456789abcdefABCDEF")!=std::string::npos) return {};
    return root/"3dmodels"/"LX_3D_User.3dshapes"/digest/"body.step";
}
}

DeviceResources PartsDatabase::resourcesLocked(const PartRecord& p,bool resolve) const
{
    DeviceResources r;
#ifdef LIXTEEN_HAS_SQLITE3
    Statement q(m_sqlite,"SELECT original,hash,filename,x,y,z,rz FROM device_resources "
                         "WHERE pid=?1 AND preferred=?2 AND mpn=?3 AND maker=?4 AND code=?5");
    if (q.bind(1,p.part_id) && q.bind(2,p.footprint_id) && q.bind(3,p.mpn) && q.bind(4,p.manufacturer) &&
        q.bind(5,p.lcsc_part) && sqlite3_step(q.st)==SQLITE_ROW)
    {
        r.originalFootprint=q.col(0); r.modelHash=q.col(1); r.modelName=q.col(2);
        r.x=sqlite3_column_double(q.st,3); r.y=sqlite3_column_double(q.st,4);
        r.z=sqlite3_column_double(q.st,5); r.clockwise=sqlite3_column_int(q.st,6);
        if (resolve) resolveResourcesLocked(p,r);
    }
#endif
    return r;
}

DeviceResources PartsDatabase::ResourcesFor(const PartRecord& p) const
{
    std::shared_lock lock(m_mutex);
    return resourcesLocked(p);
}

void PartsDatabase::resolveResourcesLocked(const PartRecord& p,DeviceResources& r) const
{
    const auto* base=findFootprintLocked(r.originalFootprint);
    if (!base || (base->footprint_id!=r.originalFootprint && base->kicad_fpid!=r.originalFootprint))
    {r.problem="原封装缺失，请先恢复库文件";return;}
    r.originalHeight=base->body_z_mm;
    if (!r.modelHash.empty())
    {
        const auto path=personalModelFile(m_dbPath.parent_path(),r.modelHash);
        if (path.empty() || hashOf(contents(path))!=r.modelHash)
        {r.problem="自定义模型缺失或已修改，请重新选择";return;}
        r.model=path;
        return;
    }
    // Keep the original SKU's model and transform even if the user selects a
    // different footprint that happens to have a default model of its own.
    auto source=p;
    source.footprint_id=r.originalFootprint;
    const auto original=originalSymbolLocked(p);
    if (!original.empty()) source.symbol_lib_id=original;
    const auto model=CachedSupplierModel(source,*base);
    r.x=r.y=r.z=0; r.clockwise=0;
    if (!model.file.empty())
    {
        const auto seat=SupplierSeatFor(source,*base,model);
        if (!seat.known() || model.file.extension()!=".step")
        {r.problem="原模型定位未核实，请先指定个人 STEP 和位置";return;}
        r.x=seat.x; r.y=seat.y; r.z=seat.z; r.clockwise=seat.clockwise;
        r.top=seat.height;
        r.model=model.file;
    }
    else
    {
        if (HasSupplierRegistration(source,*base)) {r.problem="已绑定的原模无法读取";return;}
        r.model=stock::PartModel(&source,*base);
        if (r.model.empty()) {r.problem="请先指定当前型号的 3D 模型";return;}
        const auto mod=contents(base->disk_mod_path);
        const auto start=mod.find("(model ");
        if (start!=std::string::npos)
        {
            // User-authored non-planar transforms must never silently be discarded.
            auto xyz=[&](const std::string& name,double& x,double& y,double& z){
                auto pos=mod.find("("+name+" ",start);
                if (pos==std::string::npos) return true;
                pos=mod.find("(xyz ",pos);
                if (pos==std::string::npos) return false;
                std::istringstream in(mod.substr(pos+5));
                in.imbue(std::locale::classic());
                return bool(in>>x>>y>>z);
            };
            double a=0,b=0,c=0,sx=1,sy=1,sz=1;
            if (start!=mod.rfind("(model ") || !xyz("offset",r.x,r.y,r.z) || !xyz("rotate",a,b,c) ||
                !xyz("scale",sx,sy,sz) || a || b || std::abs(c)>360 || c!=std::round(c) ||
                sx!=1 || sy!=1 || sz!=1 || mod.find("(at ",start)!=std::string::npos)
            {r.problem="原模型含多实体或特殊变换，请先指定板面坐标 STEP";return;}
            r.clockwise=int(c);
        }
    }
}

bool PartsDatabase::SetDeviceResource(const PartRecord& expected,const ResourceChange& change,std::string& error)
{
    error.clear();
    auto fail=[&](const std::string& msg){error=msg;return false;};
#ifdef LIXTEEN_HAS_SQLITE3
    using Kind=ResourceChange::Kind;
    std::string solid;
    if (change.kind==Kind::Model)
    {
        const auto ext=ToLowerAscii(PathToUtf8String(change.source.extension()));
        if (ext!=".step" && ext!=".stp") return fail("请选择 STEP 或 STP 实体");
        solid=contents(change.source);
        StepGeometry mesh;
        if (solid.empty() || solid.size()>64u*1024*1024 || !ReadStepGeometry(solid,mesh))
            return fail("STEP 无法读取实体或超过 64 MiB，原模型未更改");
    }
    std::unique_lock lock(m_mutex);
    auto it=std::find_if(m_parts.begin(),m_parts.end(),[&](const PartRecord& p){return p.part_id==expected.part_id;});
    if (it==m_parts.end() || !sameResourceTarget(*it,expected)) return fail("器件已变化，请重新选择");
    const auto previous=resourcesLocked(*it,false);
    auto r=previous;
    if (!r.active()) r.originalFootprint=it->footprint_id;
    auto next=*it;
    const auto sid=originalSymbolLocked(*it);
    const auto* s=findSymbolLocked(it->symbol_lib_id);
    if (change.kind==Kind::Footprint)
        next.footprint_id=change.footprint.empty()?r.originalFootprint:change.footprint;
    const auto* f=findFootprintLocked(next.footprint_id);
    if (!s || s->symbol_id!=next.symbol_lib_id || !f ||
        (f->footprint_id!=next.footprint_id && f->kicad_fpid!=next.footprint_id))
        return fail("找不到精确的符号或封装，请重新选择");
    if (change.kind==Kind::Footprint && !change.footprint.empty())
    {
        if (f->source_kind=="project") return fail("请先将工程封装另存到个人库");
        next.footprint_id=f->footprint_id;
    }
    if (change.kind==Kind::Model || change.kind==Kind::Position)
    {
        if (change.kind==Kind::Model)
        {
            r.modelHash=hashOf(solid);
            r.modelName=PathToUtf8String(change.source.filename());
            if (r.modelHash.empty()) return fail("无法计算模型摘要");
        }
        if (r.modelHash.empty()) return fail("请先选择个人模型");
        r.x=change.x; r.y=change.y; r.z=change.z; r.clockwise=change.clockwise;
        for (double d : {r.x,r.y,r.z})
            if (!std::isfinite(d) || std::abs(d)>1000) return fail("偏移超出范围");
        if (r.clockwise< -360 || r.clockwise>360) return fail("旋转角度应在 ±360° 以内");
        if (change.kind==Kind::Model)
        {
            const auto root=m_dbPath.parent_path();
            if (!publishPersonalFile(root,personalModelFile(root,r.modelHash),solid,true))
                return fail("个人模型保存失败或同名内容已变化，未覆盖");
        }
    }
    else if (change.kind==Kind::OriginalModel)
    {
        r.modelHash.clear();r.modelName.clear();
        r.x=r.y=r.z=0; r.clockwise=0;
    }
    const bool restore=next.footprint_id==r.originalFootprint && r.modelHash.empty();
    if (restore) r={};
    else resolveResourcesLocked(*it,r);
    const auto a=snapshot(next,s,f,sid,r);
    if (!a.problem.empty()) return fail(a.problem);
    const auto report=AuditBoundLibraryItemLrc(a.symbol,a.mod,f->footprint_id,next.category,{},f->source_kind,a.boundModelUri);
    for (const auto& row:report.pin_pad_table)
        if (!row.has_symbol || !row.has_pad || row.status=="duplicate_pin")
            return fail(row.pin_number+" 号"+(!row.has_pad?"缺焊盘":!row.has_symbol?"缺引脚":"引脚重复"));
    if (!completeMap(report,*s,*f))
        return fail(report.issues.empty()?"焊盘与引脚的对应关系不完整":report.issues.front().message);
    auto* db=static_cast<sqlite3*>(m_sqlite);
    if (!db || sqlite3_exec(db,"SAVEPOINT resource_choice",nullptr,nullptr,nullptr)!=SQLITE_OK)
        return fail("无法开始保存");
    Statement q(db,restore ? "DELETE FROM device_resources WHERE pid=?1" :
        "INSERT OR REPLACE INTO device_resources(pid,original,preferred,mpn,maker,code,hash,filename,x,y,z,rz)"
        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)");
    Statement link(db,"UPDATE symbol_preferences SET fid=?2 WHERE pid=?1 AND fid=?3");
    if (!q.bind(1,it->part_id) || (!restore &&
        (!q.bind(2,r.originalFootprint) || !q.bind(3,next.footprint_id) || !q.bind(4,next.mpn) ||
         !q.bind(5,next.manufacturer) || !q.bind(6,next.lcsc_part) || !q.bind(7,r.modelHash) || !q.bind(8,r.modelName) ||
         sqlite3_bind_double(q.st,9,r.x)!=SQLITE_OK || sqlite3_bind_double(q.st,10,r.y)!=SQLITE_OK ||
         sqlite3_bind_double(q.st,11,r.z)!=SQLITE_OK || sqlite3_bind_int(q.st,12,r.clockwise)!=SQLITE_OK)) ||
        sqlite3_step(q.st)!=SQLITE_DONE || !link.bind(1,it->part_id) || !link.bind(2,next.footprint_id) ||
        !link.bind(3,it->footprint_id) || sqlite3_step(link.st)!=SQLITE_DONE ||
        !revokeReviewLocked('p',it->part_id,"更换器件封装或模型") ||
        sqlite3_exec(db,"RELEASE resource_choice",nullptr,nullptr,nullptr)!=SQLITE_OK)
    {
        sqlite3_exec(db,"ROLLBACK TO resource_choice; RELEASE resource_choice",nullptr,nullptr,nullptr);
        return fail("保存失败，已保留原绑定");
    }
    it->footprint_id=next.footprint_id;
    it->verify_status="unverified";it->verified_note="资源已更改，待审核";
    invalidateReuseCacheLocked();
    return true;
#else
    return fail("本构建缺少 SQLite");
#endif
}

bool PartsDatabase::SavePersonalCopy(const PartRecord& expected,bool symbol,const std::string& name,
                                     std::string& created,std::string& error)
{
    error.clear(); created.clear();
    auto fail=[&](const std::string& msg){error=msg;return false;};
    if (name.empty() || name.size()>96 || util::SanitizeSafeFileStem(name)!=name ||
        name.find_first_of(" ()\t#;$")!=std::string::npos)
        return fail("名称请用中文、字母、数字、点、下划线或短横线");
    const auto root=DatabasePath().parent_path();
    const auto p=FindPartCopy(expected.part_id);
    if (!p || !sameResourceTarget(*p,expected)) return fail("器件已变化，请重新选择");
    if (symbol)
    {
        if (FindSymbol(name)) return fail("已有同名符号，换个名称再保存");
        const auto* s=FindSymbol(p->symbol_lib_id);
        if (!s || s->symbol_id!=p->symbol_lib_id || s->reference_prefix=="#PWR") return fail("找不到源符号");
        auto rec=*s;
        const auto source=contents(rec.disk_sym_lib_path);
        auto body=definition(source,rec.symbol_name);
        if (body.empty() || body.find("(extends ")!=std::string::npos)
            return fail("无法独立复制该符号，请先检查原定义及继承关系");
        // Preserve graphical items, text, alternate pin functions and all unit/style suffixes.
        const auto old="(symbol \""+EscapeSexprString(rec.symbol_name);
        const auto replacement="(symbol \""+EscapeSexprString(name);
        for (std::size_t i=0;(i=body.find(old,i))!=std::string::npos;)
        {
            const auto tail=i+old.size();
            if (tail==body.size() || (body[tail]!='"' && body[tail]!='_')) {i=tail;continue;}
            body.replace(i,old.size(),replacement);
            i+=replacement.size();
        }
        // One independently editable file prevents a native editor with an unsaved
        // buffer from overwriting another concurrently created personal drawing.
        rec.lib_nick="LX_SYM_My_"+name;
        rec.symbol_name=name;
        rec.symbol_id=rec.lib_nick+":"+name;
        rec.display_name=name;
        rec.source_kind="user"; rec.revision=1;
        rec.verify_status="unverified"; rec.verified_note.clear();
        rec.disk_sym_lib_path=root/"symbols"/PathFromUtf8(rec.lib_nick+".kicad_sym");
        std::string_view version;
        std::size_t end=0;
        const auto start=source.find("(version ");
        if (start==std::string::npos || !TryExtractSubExpr(source,start,version,end)) return fail("无法读取符号库版本");
        const auto lib="(kicad_symbol_lib\n  "+std::string(version)+"\n  (generator \"vialeap\")\n  "+body+"\n)\n";
        if (definition(lib,name)!=body || !publishPersonalFile(root,rec.disk_sym_lib_path,lib,false))
            return fail("符号副本保存失败或文件已存在，未覆盖");
        if (!UpsertGlobalSymbol(rec,&error)) return false;
        created=rec.symbol_id;
    }
    else
    {
        if (FindExactFootprint(name)) return fail("已有同名封装，换个名称再保存");
        auto f=FindExactFootprint(p->footprint_id);
        if (!f) return fail("找不到源封装");
        auto body=contents(f->disk_mod_path);
        const auto prior=CachedSupplierModel(*p,*f);
        if (prior.file.extension()==".step")
        {
            const auto bound=BindDeviceLand(*p,*f,prior);
            if (bound.file.empty()) return fail(bound.error);
            body=bound.text;
            f->model_3d_path=prior.file;
        }
        const auto old=StripLibPrefix(f->kicad_fpid);
        if (!body.starts_with("(footprint \""+EscapeSexprString(old)+"\"")) return fail("原封装名称与文件不符");
        body.replace(12,EscapeSexprString(old).size(),EscapeSexprString(name));
        const auto value="(property \"Value\" \""+EscapeSexprString(old)+"\"";
        if (const auto at=body.find(value);at!=std::string::npos)
            body.replace(at,value.size(),"(property \"Value\" \""+EscapeSexprString(name)+"\"");
        f->disk_mod_path=root/"footprints"/"LX_FP_User.pretty"/PathFromUtf8(name+".kicad_mod");
        f->kicad_fpid="LX_FP_User:"+name;
        f->footprint_id=f->standard_code=f->display_name=name;
        f->aliases_json.clear(); f->geom_fingerprint.clear(); f->base_footprint_id=name;
        f->source_kind="user";f->revision=1;f->verify_status="unverified";f->verified_note.clear();
        if (!publishPersonalFile(root,f->disk_mod_path,body,false)) return fail("封装副本保存失败或文件已存在，未覆盖");
        if (!UpsertCustomFootprint(*f,&error)) return false;
        created=name;
    }
    return true;
}
