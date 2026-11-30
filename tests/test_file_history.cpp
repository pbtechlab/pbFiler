#include "ops/file_history.h"
#include "ops/file_ops.h"
#include "core/path.h"
#include <fstream>
#include <future>
#include <set>
#include <iostream>
#include <stdexcept>
#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#include "platform/win/shell_namespace.h"
#endif
using namespace pbfiler;
namespace fs=std::filesystem;
namespace {
void check(bool yes,const char *message){if(!yes)throw std::runtime_error(message);}
void write(const fs::path &p,const std::string &s){fs::create_directories(p.parent_path());std::ofstream(p,std::ios::binary)<<s;}
std::string read(const fs::path &p){std::ifstream f(p,std::ios::binary);return {std::istreambuf_iterator<char>(f),{}};}
struct Fixture {
    fs::path root=fs::temp_directory_path()/path::from_utf8("pbfiler-history-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path source=root/"source",target=root/"target";
    std::shared_ptr<FileHistory> history=std::make_shared<FileHistory>(root/"cache");
    Fixture(){fs::create_directories(source);fs::create_directories(target);}
    ~Fixture(){history.reset();std::error_code ec;fs::remove_all(root,ec);}
    platform::OperationControl control(){platform::OperationControl c;c.history=history;return c;}
    void undo(){auto r=history->replay(false);if(r.failed)std::cerr<<"Undo: "<<r.message<<'\n';check(!r.failed&&r.succeeded,"Undo failed");}
    void redo(){auto r=history->replay(true);if(r.failed)std::cerr<<"Redo: "<<r.message<<'\n';check(!r.failed&&r.succeeded,"Redo failed");}
};
void concurrent_creation()
{
    Fixture fixture;
    write(fixture.source / "same.txt", "keep");
    for (auto create : {FileOps::create_text_file, FileOps::create_folder}) {
        std::promise<void> start;
        auto ready = start.get_future().share();
        std::vector<std::future<fs::path>> results;
        for (int i = 0; i < 12; ++i) {
            results.push_back(std::async(std::launch::async, [&, ready] {
                ready.wait();
                fs::path created;
                std::string error;
                if (!create(fixture.source, "same.txt", created, error))
                    throw std::runtime_error(error);
                return created;
            }));
        }
        start.set_value();
        std::set<fs::path> paths;
        for (auto &result : results) paths.insert(result.get());
        check(paths.size() == results.size(), "concurrent creations returned the same name");
    }
    check(read(fixture.source / "same.txt") == "keep", "existing file was overwritten");
    fs::path renamed;
    std::string error;
    check(!FileOps::rename(fixture.source / "same (2).txt", "same.txt", renamed, error),
          "rename replaced an existing file");
    check(read(fixture.source / "same.txt") == "keep", "rename changed existing content");
}

void matrix(){
    for(bool move:{false,true})for(int kind=0;kind<5;++kind){
        Fixture f;std::vector<fs::path> sources;
        for(int n=0;n<(kind==1||kind==3||kind==4?2:1);++n){bool dir=kind==2||kind==3||(kind==4&&n==1);
            auto p=f.source/path::from_utf8("日本語 "+std::to_string(n)+(dir?"":".txt"));
            if(dir){write(p/"nested"/path::from_utf8("内容.txt"),"folder payload");fs::create_directory(p/"empty");}else write(p,"file payload");sources.push_back(p);}
        auto r=FileOps::paste(sources,move?platform::ClipboardAction::Move:platform::ClipboardAction::Copy,f.target,platform::CollisionPolicy::Replace,f.control());
        if(r.failed)std::cerr<<"Transfer: "<<r.message<<'\n';check(r.succeeded==sources.size(),"matrix transfer failed");check(f.history->state().can_undo,"completed transfer not recorded");
        f.undo();for(auto &p:sources){check(fs::exists(p),"Undo lost original");check(!fs::exists(f.target/p.filename()),"Undo left copied/moved target");}
        check(f.history->state().can_redo,"Undo did not enable Redo");f.redo();
        for(auto &p:sources){auto t=f.target/p.filename();check(fs::exists(p)!=move,"Redo source semantics");check(fs::exists(t),"Redo target missing");if(fs::is_directory(t)){check(read(t/"nested"/path::from_utf8("内容.txt"))=="folder payload","Redo nested content");check(fs::is_empty(t/"empty"),"Redo empty directory");}else check(read(t)=="file payload","Redo bytes");}
        f.undo();f.redo();std::cout<<"PASS matrix move="<<move<<" kind="<<kind<<std::endl;
    }
}
void conflicts(){
    Fixture f;auto p=f.source/"a.txt",t=f.target/"a.txt";write(p,"new");write(t,"original bytes");
    auto r=FileOps::paste({p},platform::ClipboardAction::Copy,f.target,platform::CollisionPolicy::Replace,f.control());check(r.succeeded==1,"overwrite failed");
    f.undo();check(read(t)=="original bytes","Undo overwrite lost old content");f.redo();check(read(t)=="new","Redo overwrite bytes");
    write(t,"external edit must survive");auto refused=f.history->replay(false);check(refused.failed&&read(t)=="external edit must survive","Undo overwrote an external edit");
    Fixture g;auto a=g.source/"same.txt";write(a,"copy in place");
    auto copy=FileOps::paste({a},platform::ClipboardAction::Copy,g.source,platform::CollisionPolicy::Ask,g.control());check(copy.succeeded==1,"copy in place failed");
    check(std::distance(fs::directory_iterator(g.source),fs::directory_iterator{})==2,"native copy name missing");
    g.undo();check(read(a)=="copy in place"&&std::distance(fs::directory_iterator(g.source),fs::directory_iterator{})==1,"Undo copy in place touched original");g.redo();
    Fixture h;auto m=h.source/"x.txt",mt=h.target/"x.txt";write(m,"moved");write(mt,"replaced");
    check(FileOps::paste({m},platform::ClipboardAction::Move,h.target,platform::CollisionPolicy::Replace,h.control()).succeeded==1,"move replace");
    h.undo();check(read(m)=="moved"&&read(mt)=="replaced","Undo move replace");h.redo();check(!fs::exists(m)&&read(mt)=="moved","Redo move replace");
    h.undo();write(m,"changed source");check(h.history->replay(true).failed&&read(m)=="changed source","Redo clobbered changed source");
    std::cout<<"PASS overwrite, KeepBoth, and external conflicts"<<std::endl;
    Fixture preserved;auto input=preserved.source/"same.bin",output=preserved.target/"same.bin";
    write(input,"original");check(FileOps::paste({input},platform::ClipboardAction::Copy,preserved.target,platform::CollisionPolicy::Replace,preserved.control()).succeeded==1,"content guard fixture");
    const auto date=fs::last_write_time(output);write(output,"modified");fs::last_write_time(output,date);
    check(preserved.history->replay(false).failed&&read(output)=="modified","Undo missed same-size, same-time content edit");
}
void creation_and_rename(){
    Fixture f;fs::path created;std::string error;
    check(FileOps::create_text_file(f.source,"created.txt",created,error),"create file");f.history->created(created);
    fs::path named;check(FileOps::rename(created,"named.txt",named,error),"name new file");f.history->renamed(created,named);
    f.undo();check(!fs::exists(created)&&!fs::exists(named)&&!f.history->state().can_undo,"new-item rename was not grouped");f.redo();check(fs::exists(named),"Redo created item");
    fs::path renamed;check(FileOps::rename(named,"Renamed.txt",renamed,error),"rename");f.history->renamed(named,renamed);
    f.undo();check(fs::exists(named)&&!fs::exists(renamed),"Undo rename");f.redo();check(fs::exists(renamed),"Redo rename");
#if defined(_WIN32)
    fs::path case_name;check(FileOps::rename(renamed,"renamed.txt",case_name,error),"case rename");f.history->renamed(renamed,case_name);f.undo();f.redo();
#endif
    Fixture g;check(FileOps::create_folder(g.source,"New folder",created,error),"new folder");g.history->created(created);g.undo();g.redo();check(fs::is_directory(created),"Redo folder");
    write(created/"new child.txt","external");check(g.history->replay(false).failed&&fs::exists(created/"new child.txt"),"Undo new folder lost an external child");
    std::cout<<"PASS creation, inline-name grouping, rename, case-only rename"<<std::endl;
    Fixture swapped;auto left=swapped.source/"a.txt",right=swapped.source/"b.txt",temporary=swapped.source/"stage";
    write(left,"A");write(right,"B");fs::last_write_time(right,fs::last_write_time(left));
    fs::rename(left,temporary);fs::rename(right,left);fs::rename(temporary,right);
    swapped.history->renamed({{left,right},{right,left}});swapped.undo();check(read(left)=="A"&&read(right)=="B","Undo cyclic bulk rename");swapped.redo();check(read(left)=="B"&&read(right)=="A","Redo cyclic bulk rename");
}
void stack_and_partial(){
    Fixture f;auto a=f.source/"a.txt",b=f.source/"b.txt";write(a,"a");write(b,"b");
    check(FileOps::paste({a},platform::ClipboardAction::Copy,f.target,platform::CollisionPolicy::Skip,f.control()).succeeded==1,"first copy");
    f.undo();check(f.history->state().can_redo,"redo missing");
    std::stop_source stop;stop.request_stop();auto control=f.control();control.stop=stop.get_token();
    FileOps::paste({b},platform::ClipboardAction::Copy,f.target,platform::CollisionPolicy::Skip,control);check(f.history->state().can_redo,"cancel cleared Redo");
    auto partial=FileOps::paste({b,f.source/"absent.txt"},platform::ClipboardAction::Copy,f.target,platform::CollisionPolicy::Skip,f.control());
    check(partial.succeeded==1&&partial.failed==1,"partial fixture result");check(!f.history->state().can_redo,"new operation did not clear Redo");f.undo();check(!fs::exists(f.target/b.filename()),"partial success not undoable");f.redo();
    auto active=f.history->begin("history.copy");active->capture(a,false);
    check(!f.history->state().can_undo&&f.history->replay(false).failed,"Undo raced active transaction");
    auto overlapping=f.history->begin("history.copy");bool refused=false;try{overlapping->capture(a,false);}catch(...){refused=true;}check(refused,"overlapping transactions allowed");overlapping->finish();active->finish();
    auto first=std::async(std::launch::async,[&]{return FileOps::paste({a},platform::ClipboardAction::Copy,f.target,platform::CollisionPolicy::Replace,f.control());});
    fs::create_directory(f.source/"parallel");
    auto second=std::async(std::launch::async,[&]{return FileOps::paste({b},platform::ClipboardAction::Copy,f.source/"parallel",platform::CollisionPolicy::Replace,f.control());});
    check(first.get().succeeded==1&&second.get().succeeded==1,"independent transfers did not both complete");
    std::cout<<"PASS stack invalidation, cancellation, partial failure, active/overlap guards"<<std::endl;
}
void deletion(){
    Fixture f;auto file=f.source/path::from_utf8("削除.txt"),folder=f.source/path::from_utf8("削除フォルダー");write(file,"deleted bytes");write(folder/"nested.txt","deleted nested");
    for(auto p:{file,folder}){
        auto control=f.control();fs::path trash;
        control.trashed=[&](const fs::path &from,const fs::path &to){if(path::equivalent_lexical(from,p))trash=to;};
        auto r=FileOps::trash({p},control);if(r.failed)std::cerr<<r.message<<'\n';check(r.succeeded==1&&!fs::exists(p),"trash failed");
        check(!trash.empty()&&fs::exists(trash),"native Trash destination was not reported");
        f.undo();check(fs::exists(p)&&!fs::exists(trash),"Undo trash did not consume original recycled item");
#if defined(_WIN32)
        bool still_listed=false;std::string enumeration_error;
        platform::enumerate_shell_folder(path::normalize(L"shell:RecycleBinFolder"),true,
            [&](FileEntry entry){if(path::equivalent_lexical(entry.path,trash))still_listed=true;return true;},enumeration_error);
        check(enumeration_error.empty()&&!still_listed,"Undo left its item visible in the Recycle Bin");
#endif
        f.redo();check(!fs::exists(p),"Redo trash missing");f.undo();
        check(fs::is_directory(p)?read(p/"nested.txt")=="deleted nested":read(p)=="deleted bytes","restored trash content");
    }
    std::cout<<"PASS real Trash delete -> Undo -> Redo -> Undo for file/folder"<<std::endl;
}
}
int main(int argc,char **){try{
    concurrent_creation();
#if defined(__APPLE__)
    // pbFiler deliberately delegates macOS transfers and Trash to NSWorkspace;
    // the application-private filesystem history is not attached to them.
    creation_and_rename();
#else
    matrix();conflicts();creation_and_rename();stack_and_partial();
    if(argc>1){
#if defined(_WIN32)
        wchar_t station[256]{};DWORD bytes=0;check(GetUserObjectInformationW(GetProcessWindowStation(),UOI_NAME,station,sizeof(station),&bytes)&&_wcsicmp(station,L"WinSta0"),"Trash QA requires private station");
#endif
        deletion();
    }
#endif
    return 0;
}catch(const std::exception &e){std::cerr<<"FAIL "<<e.what()<<std::endl;return 1;}}
