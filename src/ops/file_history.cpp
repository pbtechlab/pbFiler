#include "ops/file_history.h"
#include "core/path.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <set>
#include <stdexcept>
#include <thread>

namespace pbfiler {
namespace {
namespace fs = std::filesystem;
std::atomic<std::uint64_t> sessions{0};
bool item_exists(const fs::path &p) {
    std::error_code ec;
    const auto s = fs::symlink_status(path::for_io(p), ec);
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) return false;
    if (ec) throw fs::filesystem_error("history", p, ec);
    return s.type() != fs::file_type::not_found;
}
bool overlaps(const fs::path &a, const fs::path &b) {
    return path::is_same_or_descendant(a,b) || path::is_same_or_descendant(b,a);
}
// Renames use shallow metadata only. Destructive replay also compares file
// contents, including edits which preserve both size and modification time.
std::string stamp(const fs::path &location, bool deep) {
    const auto &p = path::for_io(location);
    if (!item_exists(p)) return {};
    const auto one = [deep](const fs::path &p) {
        const auto s = fs::symlink_status(p);
        auto text = std::to_string(static_cast<int>(s.type())) + ":"
            + std::to_string(static_cast<unsigned>(s.permissions()));
        if (fs::is_symlink(s)) return text + ":" + path::to_utf8(fs::read_symlink(p));
        const auto duration=fs::last_write_time(p).time_since_epoch();
        const auto seconds=std::chrono::duration_cast<std::chrono::seconds>(duration);
        text += ":" + std::to_string(seconds.count()) + ":"
            + std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(duration-seconds).count());
        if (fs::is_regular_file(s)) {
            text += ":" + std::to_string(fs::file_size(p));
            if(deep){
                std::ifstream in(p,std::ios::binary);if(!in)throw std::runtime_error("history.restore_failed");
                std::array<char,65536> bytes;std::uint64_t hash=14695981039346656037ULL;
                while(in){in.read(bytes.data(),bytes.size());for(std::streamsize i=0;i<in.gcount();++i){hash^=static_cast<unsigned char>(bytes[static_cast<std::size_t>(i)]);hash*=1099511628211ULL;}}
                if(in.bad())throw std::runtime_error("history.restore_failed");
                text+=":"+std::to_string(hash);
            }
        }
        return text;
    };
    std::string result = one(p);
    if (deep && fs::is_directory(fs::symlink_status(p))) {
        std::vector<std::string> children;
        for (const auto &entry : fs::recursive_directory_iterator(p))
            children.push_back(path::to_utf8(entry.path().lexically_relative(p)) + ":" + one(entry.path()));
        std::sort(children.begin(),children.end());
        for (const auto &child : children) result += "\n" + child;
    }
    return result;
}
void clone(const fs::path &source, const fs::path &destination) {
    const auto &from = path::for_io(source);
    const auto &to = path::for_io(destination);
    if (item_exists(to)) throw std::runtime_error("history.conflict");
    fs::create_directories(to.parent_path());
    fs::copy(from,to,fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    std::vector<std::pair<fs::path,fs::path>> dates{{from,to}};
    if(fs::is_directory(fs::symlink_status(from)))for(const auto &child:fs::recursive_directory_iterator(from))
        dates.push_back({child.path(),to/child.path().lexically_relative(from)});
    for(auto i=dates.rbegin();i!=dates.rend();++i)
        if(!fs::is_symlink(fs::symlink_status(i->first)))fs::last_write_time(i->second,fs::last_write_time(i->first));
}
void move(const fs::path &source, const fs::path &destination) {
    const auto &from = path::for_io(source);
    const auto &to = path::for_io(destination);
    if (item_exists(to)) throw std::runtime_error("history.conflict");
    if (!fs::is_directory(to.parent_path())) throw std::runtime_error("history.parent_missing");
    auto ec = path::rename_no_replace(from, to);
    if (!ec) return;
    if (ec != std::errc::cross_device_link) throw fs::filesystem_error("history",from,to,ec);
    clone(from,to);
    fs::remove_all(from,ec);
    if (ec) {
        // Keep the complete staged copy and recover anything removed before
        // the error. Never replace an existing source while recovering.
        std::error_code recovery;
        fs::copy(to,from,fs::copy_options::recursive | fs::copy_options::copy_symlinks
                          | fs::copy_options::skip_existing,recovery);
        throw fs::filesystem_error("history",from,to,ec);
    }
}
}

struct FileHistory::Version {
    fs::path location, backup;
    bool trash = false;
};
struct FileHistory::PathState {
    fs::path path;
    int version = -1;
    std::string fingerprint;
    bool deep = true;
};
struct FileHistory::Entry {
    std::string action;
    fs::path directory;
    std::vector<Version> versions;
    std::vector<PathState> before, after;
    bool retain = false;
    bool name_new_item = false;
    ~Entry() { if(!retain) { std::error_code ec; fs::remove_all(directory,ec); } }
};

void FileHistory::persist(const Entry &e,const fs::path &from,const fs::path &to){
    nlohmann::json data{{"format","pbFiler.file-history"},{"version",1},{"action",e.action}};
    for(const auto &[name,states]:{std::pair{"before",&e.before},std::pair{"after",&e.after}})
        for(const auto &s:*states)data[name].push_back({{"path",path::to_utf8(s.path)},{"version",s.version}});
    for(const auto &v:e.versions)data["versions"].push_back({{"location",path::to_utf8(v.location)},
        {"backup",path::to_utf8(v.backup)},{"trash",v.trash}});
    if(!from.empty())data["pending"]={{"from",path::to_utf8(from)},{"to",path::to_utf8(to)}};
    fs::create_directories(e.directory);
    auto temporary=e.directory/"manifest.tmp";
    {std::ofstream out(temporary,std::ios::binary|std::ios::trunc);out<<data.dump(2);out.close();
        if(!out)throw std::runtime_error("history.restore_failed");}
    std::string error;
    if(!platform::atomic_replace(temporary,e.directory/"manifest.json",error))throw std::runtime_error(error);
}

FileHistory::FileHistory(fs::path cache, std::size_t limit) : limit_(limit) {
    cache_ = path::normalize(fs::absolute(cache)) / ("session-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
        + "-" + std::to_string(++sessions));
}
FileHistory::~FileHistory() {
    // Only the unique directory created by this instance is eligible.
    if (!retain_cache_) { std::error_code ec; fs::remove_all(cache_,ec); }
}
std::shared_ptr<FileHistory::Transaction> FileHistory::begin(std::string action) {
    std::lock_guard lock(mutex_);
    if (retain_cache_) throw std::runtime_error("history.recovery_required");
    if (replaying_) throw std::runtime_error("history.busy");
    auto entry = std::make_shared<Entry>(); entry->action=std::move(action);
    entry->directory=cache_/std::to_string(++serial_);
    auto result = std::shared_ptr<Transaction>(new Transaction(shared_from_this(),entry));
    ++active_; return result;
}
FileHistory::State FileHistory::state() const {
    std::lock_guard lock(mutex_); State s;
    s.busy=replaying_ || active_!=0 || retain_cache_;
    s.can_undo=!s.busy && !undo_.empty();s.can_redo=!s.busy && !redo_.empty();
    if(!undo_.empty())s.undo_action=undo_.back()->action;
    if(!redo_.empty())s.redo_action=redo_.back()->action;
    return s;
}
bool FileHistory::can_modify(const fs::path &p) const {
    std::lock_guard lock(mutex_);
    return !replaying_&&!retain_cache_&&std::none_of(reserved_.begin(),reserved_.end(),
        [&](const auto &r){return overlaps(p,r.second);});
}
void FileHistory::invalidate() {std::lock_guard lock(mutex_);if(replaying_){invalidation_pending_=true;return;}undo_.clear();redo_.clear();}
void FileHistory::seal_creation(){std::lock_guard lock(mutex_);if(!undo_.empty())undo_.back()->name_new_item=false;}
void FileHistory::commit(std::shared_ptr<Entry> entry) {
    // Called under mutex. Aborted/no-op transactions do not destroy Redo.
    if(entry->before.size()==entry->after.size())for(std::size_t i=entry->before.size();i-->0;)
        if(entry->before[i].path.native()==entry->after[i].path.native()
            &&entry->before[i].version==entry->after[i].version
            &&entry->before[i].fingerprint==entry->after[i].fingerprint){
            entry->before.erase(entry->before.begin()+i);entry->after.erase(entry->after.begin()+i);
        }
    bool changed=entry->before.size()!=entry->after.size();
    for(std::size_t i=0;!changed&&i<entry->before.size();++i)
        changed=entry->before[i].path.native()!=entry->after[i].path.native()
            ||entry->before[i].version!=entry->after[i].version
            || entry->before[i].fingerprint!=entry->after[i].fingerprint;
    if(!changed)return;
    persist(*entry);
    redo_.clear();undo_.push_back(std::move(entry));
    if(undo_.size()>limit_)undo_.erase(undo_.begin());
}
FileHistory::Transaction::Transaction(std::shared_ptr<FileHistory> owner,
    std::shared_ptr<Entry> entry):owner_(std::move(owner)),entry_(std::move(entry)){}
FileHistory::Transaction::~Transaction(){
    if(!finished_) {try{finish();}catch(...){owner_->invalidate();}}
}
void FileHistory::Transaction::capture(const fs::path &raw,bool backup,bool deep){
    auto p=path::normalize(raw);
    if(path::is_same_or_descendant(owner_->cache_,p))throw std::runtime_error("history.cache_source");
    for(const auto &s:entry_->before)
        if(path::is_same_or_descendant(p,s.path))return;
    // A parent arriving after its child is not safe to infer. Native Shell
    // callbacks arrive root-first; bulk rename supplies disjoint roots.
    for(const auto &s:entry_->before)if(overlaps(p,s.path))throw std::runtime_error("history.overlap");
    {
        std::lock_guard lock(owner_->mutex_);
        for(const auto &[transaction,other]:owner_->reserved_)
            if(transaction!=this&&overlaps(p,other))throw std::runtime_error("history.busy");
        owner_->reserved_.push_back({this,p});
    }
    PathState state{p,-1,stamp(p,deep),deep};
    if(!state.fingerprint.empty()){
        Version version{p,{}};
        if(backup){version.backup=entry_->directory/("before-"+std::to_string(entry_->versions.size()));clone(p,version.backup);}
        state.version=static_cast<int>(entry_->versions.size());entry_->versions.push_back(std::move(version));
    }
    entry_->before.push_back(std::move(state));
    // Append recovery mappings before the native operation can remove/replace
    // anything. This also identifies snapshots after an interrupted process.
    fs::create_directories(entry_->directory);
    std::ofstream journal(entry_->directory/"prepared.jsonl",std::ios::app|std::ios::binary);
    const auto &saved=entry_->before.back();
    journal<<nlohmann::json{{"path",path::to_utf8(saved.path)},{"version",saved.version},
        {"backup",saved.version<0?"":path::to_utf8(entry_->versions[saved.version].backup)}}.dump()<<'\n';
    journal.close();if(!journal)throw std::runtime_error("history.restore_failed");
}
void FileHistory::Transaction::output(const fs::path &source,const fs::path &target,bool moved){
    if(target.empty())return;
    auto actual=path::normalize(target);
    if(moved)for(auto &state:entry_->before)
        if(path::equivalent_lexical(state.path,source)&&state.version>=0){
            auto &version=entry_->versions[state.version];
            if(version.backup.empty())version.location=actual;
        }
    bool covered=false;
    for(auto &state:entry_->before)if(path::is_same_or_descendant(actual,state.path)){
        covered=true;
    }
    if(!covered)entry_->before.push_back({actual,-1,{},true});
}
void FileHistory::Transaction::trashed(const fs::path &source,const fs::path &target){
    if(target.empty())return;
    for(auto &state:entry_->before)if(path::equivalent_lexical(state.path,source)&&state.version>=0){
        auto &v=entry_->versions[state.version];v.location=target;v.trash=true;
    }
}
void FileHistory::Transaction::finish(){
    if(finished_)return;
    try{
        for(const auto &before:entry_->before){
            PathState after{before.path,-1,stamp(before.path,before.deep),before.deep};
            if(!after.fingerprint.empty()){
                if(after.fingerprint==before.fingerprint)after.version=before.version;
                for(std::size_t i=0;i<entry_->versions.size();++i){
                    if(after.version>=0)break;
                    const auto &v=entry_->versions[i];
                    if(v.backup.empty()&&path::equivalent_lexical(v.location,before.path)){
                        after.version=static_cast<int>(i);break;
                    }
                }
                if(after.version<0){after.version=static_cast<int>(entry_->versions.size());entry_->versions.push_back({before.path,{}});}
            }
            entry_->after.push_back(std::move(after));
        }
        for(auto &v:entry_->versions)if(!v.backup.empty()&&!v.trash)v.location=v.backup;
        std::lock_guard lock(owner_->mutex_);owner_->commit(entry_);
    }catch(...){
        {std::lock_guard lock(owner_->mutex_);--owner_->active_;std::erase_if(owner_->reserved_,[this](auto &r){return r.first==this;});finished_=true;}
        throw;
    }
    {std::lock_guard lock(owner_->mutex_);--owner_->active_;std::erase_if(owner_->reserved_,[this](auto &r){return r.first==this;});finished_=true;}
}
void FileHistory::created(const fs::path &p){
    auto t=begin("history.create");t->entry_->name_new_item=true;t->entry_->before.push_back({path::normalize(p),-1,{},true});t->finish();
}
void FileHistory::renamed(const fs::path &from,const fs::path &to){
    if(from.native()==to.native())return;
    auto t=begin("history.rename");auto &e=*t->entry_;
    e.versions.push_back({to,{}});
    {
        std::lock_guard lock(mutex_);
        if(active_==1&&!undo_.empty()&&redo_.empty()){
            auto &last=*undo_.back();
            if(last.action=="history.create"&&last.name_new_item&&last.after.size()==1
                &&path::equivalent_lexical(last.after[0].path,from)
                &&last.after[0].fingerprint==stamp(to,true)){
                last.after[0].path=to;
                last.versions[last.after[0].version].location=to;
                last.name_new_item=false;
                --active_;t->finished_=true;return;
            }
        }
    }
    if(path::equivalent_lexical(from,to)){
        e.before.push_back({from,0,stamp(to,false),false});
        e.after.push_back({to,0,stamp(to,false),false});
        std::lock_guard lock(mutex_);commit(t->entry_);--active_;t->finished_=true;return;
    }
    e.before.push_back({path::normalize(from),0,stamp(to,false),false});
    e.before.push_back({path::normalize(to),-1,{},false});
    e.after.push_back({path::normalize(from),-1,{},false});
    e.after.push_back({path::normalize(to),0,stamp(to,false),false});
    // Record directly: the filesystem rename already finished on the UI thread.
    std::lock_guard lock(mutex_);commit(t->entry_);--active_;t->finished_=true;
}

void FileHistory::renamed(const std::vector<std::pair<fs::path,fs::path>> &items){
    if(items.empty())return;
    if(items.size()==1){renamed(items[0].first,items[0].second);return;}
    auto t=begin("history.rename");auto &e=*t->entry_;
    for(const auto &[from,to]:items){
        int id=static_cast<int>(e.versions.size());e.versions.push_back({to,{}});
        e.before.push_back({from,id,stamp(to,false),false});
    }
    for(const auto &[from,to]:items)if(std::none_of(e.before.begin(),e.before.end(),
        [&](auto &s){return path::equivalent_lexical(s.path,to);}))e.before.push_back({to,-1,{},false});
    for(auto &before:e.before){
        PathState after{before.path,-1,{},false};
        for(std::size_t i=0;i<items.size();++i)if(path::equivalent_lexical(before.path,items[i].second)){
            after.path=items[i].second;after.version=static_cast<int>(i);after.fingerprint=stamp(after.path,false);break;
        }
        e.after.push_back(std::move(after));
    }
    std::lock_guard lock(mutex_);commit(t->entry_);--active_;t->finished_=true;
}

platform::OperationResult FileHistory::replay(bool redo,std::stop_token stop){
    platform::OperationResult result;std::shared_ptr<Entry> entry;
    {
        std::lock_guard lock(mutex_);
        if(replaying_||active_){result.failed=1;result.message="history.busy";return result;}
        auto &stack=redo?redo_:undo_;
        if(stack.empty()){result.message=redo?"history.no_redo":"history.no_undo";return result;}
        entry=stack.back();replaying_=true;
        entry->name_new_item=false;
    }
    auto &current=redo?entry->before:entry->after;
    auto &desired=redo?entry->after:entry->before;
    struct Moved {int version;fs::path from;};std::vector<Moved> moved;
    auto relocate=[&](int index,const fs::path &target){
        auto &v=entry->versions[index];auto old=v.location;
        persist(*entry,old,target);
        if(v.trash){
            std::string error;
            if(item_exists(v.location)){
                if(!platform::restore_trash_item(v.location,target,error))throw std::runtime_error(error.empty()?"history.restore_failed":error);
            }else if(!v.backup.empty()&&item_exists(v.backup))clone(v.backup,target);
            else throw std::runtime_error("history.missing_backup");
            v.trash=false;
        }else move(v.location,target);
        v.location=target;moved.push_back({index,std::move(old)});
        persist(*entry);
    };
    try{
        result.total=current.size();
        for(const auto &s:current){
            if(stop.stop_requested())throw std::runtime_error("history.cancelled");
            if(stamp(s.path,s.deep)!=s.fingerprint)throw std::runtime_error("history.changed");
        }
        // Validate every required version and parent before staging any file.
        for(const auto &s:desired)if(s.version>=0){
            const auto &v=entry->versions[s.version];
            if(!item_exists(v.location)&&(v.backup.empty()||!item_exists(v.backup)))throw std::runtime_error("history.missing_backup");
            if(!fs::is_directory(path::for_io(s.path.parent_path())))throw std::runtime_error("history.parent_missing");
        }
        fs::create_directories(entry->directory);
        for(const auto &s:current)if(s.version>=0){
            if(redo&&entry->action=="history.delete"){
                auto &v=entry->versions[s.version];auto old=v.location;
                if(v.backup.empty()||!item_exists(v.backup)){
                    v.backup=entry->directory/("delete-"+std::to_string(s.version));clone(old,v.backup);
                }
                platform::OperationControl control;control.stop=stop;control.native_progress=true;
                fs::path trashed;
                control.trashed=[&](const fs::path &,const fs::path &p){trashed=p;};
                persist(*entry,old,{});
                auto deleted=platform::move_to_trash({old},control);
                if(!deleted.succeeded||item_exists(old))throw std::runtime_error(deleted.message.empty()?"history.restore_failed":deleted.message);
                v.location=trashed.empty()?v.backup:trashed;v.trash=!trashed.empty();moved.push_back({s.version,old});
                persist(*entry);
            }else relocate(s.version,entry->directory/("park-"+std::to_string(++serial_)));
        }
        for(const auto &s:desired)if(s.version>=0)relocate(s.version,s.path);
        for(auto &s:desired)s.fingerprint=stamp(s.path,s.deep);
        persist(*entry);
        {
            std::lock_guard lock(mutex_);auto &from=redo?redo_:undo_;auto &to=redo?undo_:redo_;
            from.pop_back();to.push_back(entry);
        }
        result.succeeded=result.total;
    }catch(const std::exception &error){
        result.failed=result.total?result.total:1;result.message=error.what();result.cancelled=stop.stop_requested();
        // Roll back in reverse order. A rollback error keeps every remaining
        // version in this session's cache and leaves the history entry intact.
        bool rollback_failed=false;
        for(auto i=moved.rbegin();i!=moved.rend();++i){
            auto &v=entry->versions[i->version];
            try{
                if(v.trash){std::string e;if(!platform::restore_trash_item(v.location,i->from,e))throw std::runtime_error(e);v.trash=false;}
                else move(v.location,i->from);
                v.location=i->from;
            }catch(...){rollback_failed=true;}
        }
        if(rollback_failed){result.message="history.recovery_required";entry->retain=true;std::lock_guard lock(mutex_);retain_cache_=true;}
        else for(auto &s:current)s.fingerprint=stamp(s.path,s.deep);
    }
    {std::lock_guard lock(mutex_);replaying_=false;if(invalidation_pending_){undo_.clear();redo_.clear();invalidation_pending_=false;}}
    return result;
}
} // namespace pbfiler
