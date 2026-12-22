#include "baseline.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ledgerforge::bench::sqlite {
namespace fs=std::filesystem;
using domain::Status;
namespace {
constexpr std::string_view source_id="2026-12-07 14:18:39 c63252be05c68d554991a6c822b67595ea358916c16f2c27d1c611000e56a985";
constexpr int app_id=0x4c465331;
constexpr const char* meta_schema=
    "CREATE TABLE ledger_meta(singleton INTEGER PRIMARY KEY CHECK(singleton=1),supply INTEGER NOT NULL CHECK(supply>0),seq INTEGER NOT NULL CHECK(seq>=0),account_count INTEGER NOT NULL CHECK(account_count>=1),mutation_count INTEGER NOT NULL CHECK(mutation_count=seq)) STRICT";
constexpr const char* account_schema=
    "CREATE TABLE accounts(id INTEGER PRIMARY KEY CHECK(id>=0),balance INTEGER NOT NULL CHECK(balance>=0)) STRICT";
constexpr const char* receipt_schema=
    "CREATE TABLE receipts(id BLOB PRIMARY KEY NOT NULL CHECK(length(id)=16 AND id<>zeroblob(16)),seq INTEGER NOT NULL UNIQUE CHECK(seq>0),op INTEGER NOT NULL CHECK(op IN(1,2)),account INTEGER,source INTEGER,dest INTEGER,amount INTEGER,outcome INTEGER NOT NULL CHECK(outcome BETWEEN 0 AND 4),CHECK((op=1 AND account IS NOT NULL AND account>0 AND source IS NULL AND dest IS NULL AND amount IS NULL AND outcome IN(0,1)) OR (op=2 AND account IS NULL AND source IS NOT NULL AND dest IS NOT NULL AND amount IS NOT NULL AND source>=0 AND dest>=0 AND source<>dest AND amount>0 AND outcome IN(0,2,3,4)))) STRICT";

[[noreturn]] void sql_error(int rc) {
    // Never log a SQL statement, a path or a request payload.
    throw std::runtime_error("SQLite error code "+std::to_string(rc));
}
void check(int rc) { if(rc!=SQLITE_OK) sql_error(rc); }
void exec(sqlite3* db,const char* sql) { check(sqlite3_exec(db,sql,nullptr,nullptr,nullptr)); }
void require(bool condition,const char* what) { if(!condition) throw std::runtime_error(what); }
void validate_limits(Limits limits) {
    if(limits.domain_limits.max_accounts==0 || limits.domain_limits.max_accounts>100000 ||
       limits.domain_limits.max_mutations>1000000 || limits.max_group_jobs==0 || limits.max_group_jobs>64)
        throw std::invalid_argument("SQLite baseline limits");
}
void no_reparse(const fs::path& path) {
#ifdef _WIN32
    const auto flags=GetFileAttributesW(path.c_str());
    if(flags==INVALID_FILE_ATTRIBUTES || (flags&FILE_ATTRIBUTE_REPARSE_POINT)!=0)
        throw std::invalid_argument("SQLite baseline reparse/attribute failure");
#else
    (void)path;
#endif
}
void check_file(const fs::path& path,bool required) {
    std::error_code ec;
    const auto st=fs::symlink_status(path,ec);
    if(st.type()==fs::file_type::not_found &&
       (!ec || ec==std::errc::no_such_file_or_directory)) {
        if(required) throw std::invalid_argument("expected existing SQLite baseline file");
        return;
    }
    if(ec || !fs::is_regular_file(st)) throw std::invalid_argument("nonregular SQLite baseline file");
    no_reparse(path);
}
void check_sidecars(const fs::path& dir,bool require_db) {
    check_file(dir/"ledger.sqlite3",require_db);
    check_file(dir/"ledger.sqlite3-wal",false);
    check_file(dir/"ledger.sqlite3-shm",false);
    check_file(dir/"ledger.sqlite3-journal",false);
}
fs::path directory_path(const fs::path& input) {
    if(input.empty()) throw std::invalid_argument("empty SQLite directory");
    const auto path=fs::absolute(input).lexically_normal();
    if(path.filename().empty() || path.filename()==".") throw std::invalid_argument("SQLite directory path");
    return path;
}
std::string utf8_path(const fs::path& path) {
    const auto u=path.u8string();
    auto result=std::string(reinterpret_cast<const char*>(u.data()),u.size());
    if(result.find('\0')!=std::string::npos) throw std::invalid_argument("NUL in SQLite path");
    return result;
}
struct Db {
    sqlite3* ptr=nullptr;
    ~Db() { if(ptr) (void)sqlite3_close_v2(ptr); }
    Db(const Db&)=delete; Db& operator=(const Db&)=delete;
    Db()=default;
    void close() {
        if(!ptr) return;
        const auto rc=sqlite3_close(ptr);
        if(rc==SQLITE_OK) ptr=nullptr;
        else sql_error(rc);
    }
};
class Stmt {
public:
    Stmt(sqlite3* db,const char* sql) {
        const auto rc=sqlite3_prepare_v3(db,sql,-1,SQLITE_PREPARE_PERSISTENT,&ptr_,nullptr);
        if(rc!=SQLITE_OK) { if(ptr_) (void)sqlite3_finalize(ptr_); sql_error(rc); }
        require(ptr_!=nullptr,"empty SQL statement");
    }
    ~Stmt() { if(ptr_) (void)sqlite3_finalize(ptr_); }
    Stmt(const Stmt&)=delete; Stmt& operator=(const Stmt&)=delete;
    void integer(int n,std::uint64_t value) {
        if(value>domain::max_value) throw std::invalid_argument("SQLite signed integer bound");
        check(sqlite3_bind_int64(ptr_,n,static_cast<sqlite3_int64>(value)));
    }
    void blob(int n,const domain::RequestId& id) {
        check(sqlite3_bind_blob(ptr_,n,id.data(),static_cast<int>(id.size()),SQLITE_TRANSIENT));
    }
    void null(int n) { check(sqlite3_bind_null(ptr_,n)); }
    bool row() {
        const auto rc=sqlite3_step(ptr_);
        if(rc==SQLITE_ROW) return true;
        if(rc==SQLITE_DONE) return false;
        sql_error(rc);
    }
    void reset() { check(sqlite3_reset(ptr_));check(sqlite3_clear_bindings(ptr_)); }
    void end_rows() { require(!row(),"unexpected additional SQL row");reset(); }
    void execute() { end_rows(); }
    std::uint64_t value(int n) const {
        require(sqlite3_column_type(ptr_,n)==SQLITE_INTEGER,"noninteger SQL field");
        const auto v=sqlite3_column_int64(ptr_,n);
        require(v>=0,"negative SQL field");
        return static_cast<std::uint64_t>(v);
    }
    bool is_null(int n) const { return sqlite3_column_type(ptr_,n)==SQLITE_NULL; }
    domain::RequestId id(int n) const {
        require(sqlite3_column_type(ptr_,n)==SQLITE_BLOB &&
            sqlite3_column_bytes(ptr_,n)==16,"invalid receipt ID blob");
        domain::RequestId result{};
        const auto* p=sqlite3_column_blob(ptr_,n);
        require(p!=nullptr,"missing receipt ID");
        std::memcpy(result.data(),p,result.size());
        require(domain::valid_request_id(result),"zero receipt ID");
        return result;
    }
    std::string text(int n) const {
        require(sqlite3_column_type(ptr_,n)==SQLITE_TEXT,"nontext SQL field");
        const auto* p=sqlite3_column_text(ptr_,n);
        require(p!=nullptr,"missing SQL text");
        const auto size=sqlite3_column_bytes(ptr_,n);
        require(size>=0 && size<=16384,"SQL text field bound");
        return std::string(reinterpret_cast<const char*>(p),static_cast<std::size_t>(size));
    }
    void close() {
        auto* p=std::exchange(ptr_,nullptr);
        if(p) check(sqlite3_finalize(p));
    }
private:
    sqlite3_stmt* ptr_=nullptr;
};
std::uint64_t pragma_int(sqlite3* db,const char* sql) {
    Stmt s(db,sql);require(s.row(),"missing pragma");const auto value=s.value(0);s.end_rows();s.close();return value;
}
std::string pragma_text(sqlite3* db,const char* sql) {
    Stmt s(db,sql);require(s.row(),"missing pragma");auto value=s.text(0);s.end_rows();s.close();return value;
}
struct Meta {
    domain::Amount supply;
    domain::CommitSeq seq;
    std::size_t accounts,mutations;
};
Meta read_meta(Stmt& s,Limits limits) {
    require(s.row(),"missing ledger meta");
    const auto supply=s.value(0),seq=s.value(1),accounts=s.value(2),mutations=s.value(3);
    s.end_rows();
    require(supply>0 && accounts>0 && accounts<=limits.domain_limits.max_accounts &&
        mutations<=limits.domain_limits.max_mutations && seq==mutations,"ledger meta bounds");
    return {supply,seq,static_cast<std::size_t>(accounts),static_cast<std::size_t>(mutations)};
}
domain::Receipt decode_receipt(Stmt& s) {
    const auto id=s.id(0);
    const auto seq=s.value(1),op=s.value(2),outcome=s.value(7);
    require(seq>0 && outcome<=4,"invalid receipt seq/outcome");
    domain::Mutation mutation{id,domain::CreateAccount{1}};
    if(op==1) {
        require(s.is_null(4)&&s.is_null(5)&&s.is_null(6)&&outcome<=1,"invalid create receipt");
        mutation.payload=domain::CreateAccount{s.value(3)};
    } else {
        require(op==2 && s.is_null(3) && outcome!=1,"invalid transfer receipt");
        mutation.payload=domain::Transfer{s.value(4),s.value(5),s.value(6)};
    }
    require(domain::valid_mutation(mutation),"invalid canonical receipt payload");
    return {mutation,static_cast<Status>(outcome),seq};
}
constexpr const char* meta_select="SELECT supply,seq,account_count,mutation_count FROM ledger_meta WHERE singleton=1";
struct Queries {
    explicit Queries(sqlite3* db):
        meta(db,meta_select), account(db,"SELECT balance FROM accounts WHERE id=?1"),
        receipt(db,"SELECT id,seq,op,account,source,dest,amount,outcome FROM receipts WHERE id=?1"),
        create(db,"INSERT INTO accounts(id,balance) VALUES(?1,?2)"),
        balance(db,"UPDATE accounts SET balance=?2 WHERE id=?1"),
        insert_receipt(db,"INSERT INTO receipts(id,seq,op,account,source,dest,amount,outcome) VALUES(?1,?2,?3,?4,?5,?6,?7,?8)"),
        update_meta(db,"UPDATE ledger_meta SET seq=?1,account_count=?2,mutation_count=?3 WHERE singleton=1"){}
    Stmt meta,account,receipt,create,balance,insert_receipt,update_meta;
    void close() {
        // Explicit finalize checks; remaining RAII statements still finalize
        // if an unexpected finalize error occurs.
        meta.close();account.close();receipt.close();create.close();
        balance.close();insert_receipt.close();update_meta.close();
    }
};
void one_changed(sqlite3* db) { require(sqlite3_changes(db)==1,"unexpected SQLite write count"); }
std::optional<domain::Amount> find_account(Queries& q,domain::AccountId id) {
    q.account.integer(1,id);
    if(!q.account.row()) { q.account.reset();return std::nullopt; }
    const auto value=q.account.value(0);q.account.end_rows();return value;
}
std::optional<domain::Receipt> find_receipt(Queries& q,const domain::RequestId& id) {
    q.receipt.blob(1,id);
    if(!q.receipt.row()) { q.receipt.reset();return std::nullopt; }
    auto r=decode_receipt(q.receipt);q.receipt.end_rows();
    require(r.mutation.request_id==id,"receipt identity mismatch");return r;
}
void create_account(sqlite3* db,Queries& q,domain::AccountId id,domain::Amount amount) {
    q.create.integer(1,id);q.create.integer(2,amount);q.create.execute();one_changed(db);
}
void set_balance(sqlite3* db,Queries& q,domain::AccountId id,domain::Amount amount) {
    q.balance.integer(1,id);q.balance.integer(2,amount);q.balance.execute();one_changed(db);
}
void store_receipt(sqlite3* db,Queries& q,const domain::Mutation& m,domain::CommitSeq seq,Status status) {
    auto& s=q.insert_receipt;s.blob(1,m.request_id);s.integer(2,seq);
    if(const auto* c=std::get_if<domain::CreateAccount>(&m.payload)) {
        s.integer(3,1);s.integer(4,c->account_id);s.null(5);s.null(6);s.null(7);
    } else {
        const auto& t=std::get<domain::Transfer>(m.payload);
        s.integer(3,2);s.null(4);s.integer(5,t.from);s.integer(6,t.to);s.integer(7,t.amount);
    }
    s.integer(8,static_cast<std::uint64_t>(status));s.execute();one_changed(db);
}
void verify_schema(sqlite3* db) {
    require(pragma_int(db,"PRAGMA application_id")==app_id && pragma_int(db,"PRAGMA user_version")==1,
        "unexpected SQLite ledger application/schema version");
    std::map<std::string,std::string_view> expected{
        {"ledger_meta",meta_schema},{"accounts",account_schema},{"receipts",receipt_schema}};
    Stmt schema(db,"SELECT name,sql FROM sqlite_schema WHERE sql IS NOT NULL ORDER BY name");
    std::size_t count=0;
    while(schema.row()) {
        require(++count<=3,"unexpected SQLite schema objects");
        const auto name=schema.text(0),sql=schema.text(1);
        const auto found=expected.find(name);
        require(found!=expected.end() && found->second==sql,"SQLite schema mismatch");
        expected.erase(found);
    }
    schema.reset();schema.close();require(expected.empty(),"missing SQLite schema");
    require(pragma_text(db,"PRAGMA integrity_check(1)")=="ok","SQLite integrity check failed");
}
void validate_history(sqlite3* db,Limits limits) {
    verify_schema(db);
    Stmt meta_stmt(db,meta_select);
    const auto meta=read_meta(meta_stmt,limits);meta_stmt.close();
    // Temporary semantic oracle for verified reopening only. It is never
    // retained or consulted by timed SQL operations.
    domain::Ledger oracle(meta.supply,limits.domain_limits);
    Stmt receipts(db,"SELECT id,seq,op,account,source,dest,amount,outcome FROM receipts ORDER BY seq");
    std::size_t n=0;
    while(receipts.row()) {
        require(++n<=meta.mutations,"receipt count exceeds ledger meta");
        const auto receipt=decode_receipt(receipts);
        require(oracle.replay(receipt.mutation,receipt.sequence,receipt.status),"invalid semantic receipt history");
    }
    receipts.reset();receipts.close();
    require(n==meta.mutations && oracle.info().sequence==meta.seq &&
            oracle.info().account_count==meta.accounts,"semantic receipt counts");
    Stmt accounts(db,"SELECT id,balance FROM accounts ORDER BY id");
    std::size_t count=0;domain::Amount sum=0;
    while(accounts.row()) {
        require(++count<=meta.accounts,"account count exceeds ledger meta");
        const auto id=accounts.value(0),balance=accounts.value(1);
        const auto expected=oracle.balance(id),next=domain::checked_add(sum,balance);
        require(expected && *expected==balance && next,"SQLite balance/history mismatch");
        sum=*next;
    }
    accounts.reset();accounts.close();
    require(count==meta.accounts && sum==meta.supply,"SQLite account count/supply mismatch");
}
void recovery_barrier(sqlite3* db) {
    // SQLite can recover a structurally complete unacknowledged WAL commit
    // left in the OS cache by a killed writer that never reached xSync.
    // Before publishing a recovered receipt, checkpoint every WAL frame,
    // check completion, and then sync the actual main DB VFS file even
    // when the checkpoint had no work. No active statements or other
    // callers may exist here. Use the already-owned VFS handle rather
    // than a conflicting second OS handle (notably on Windows).
    int log=-1,checkpointed=-1;
    check(sqlite3_wal_checkpoint_v2(db,"main",SQLITE_CHECKPOINT_FULL,&log,&checkpointed));
    require(log>=0 && checkpointed==log,"SQLite full recovery checkpoint incomplete");
    sqlite3_file* file=nullptr;
    check(sqlite3_file_control(db,"main",SQLITE_FCNTL_FILE_POINTER,&file));
    require(file && file->pMethods && file->pMethods->iVersion>=1 && file->pMethods->xSync,
        "SQLite main VFS sync unavailable");
    check(file->pMethods->xSync(file,SQLITE_SYNC_FULL));
}

RuntimeInfo configure(sqlite3* db,bool initial) {
    require(std::string_view(sqlite3_libversion())=="3.55.0" &&
        std::string_view(sqlite3_sourceid())==source_id &&
        std::string_view(SQLITE_SOURCE_ID)==source_id && sqlite3_threadsafe()==1 &&
        sqlite3_compileoption_used("OMIT_LOAD_EXTENSION") && !sqlite3_compileoption_used("NO_SYNC"),
        "SQLite dependency pin/options mismatch");
    check(sqlite3_extended_result_codes(db,1));
    check(sqlite3_busy_timeout(db,0));
    int defensive=0;check(sqlite3_db_config(db,SQLITE_DBCONFIG_DEFENSIVE,1,&defensive));
    require(defensive==1,"SQLite defensive mode");
    exec(db,"PRAGMA trusted_schema=OFF");
    exec(db,"PRAGMA foreign_keys=ON");
    const auto journal=pragma_text(db,initial?"PRAGMA journal_mode=WAL":"PRAGMA journal_mode");
    require(journal=="wal","SQLite WAL mode required");
    exec(db,"PRAGMA synchronous=FULL");
    check(sqlite3_wal_autocheckpoint(db,0));
    require(pragma_int(db,"PRAGMA synchronous")==2 && pragma_int(db,"PRAGMA wal_autocheckpoint")==0 &&
        pragma_int(db,"PRAGMA foreign_keys")==1 && pragma_int(db,"PRAGMA trusted_schema")==0,
        "SQLite connection durability/policy mismatch");
    RuntimeInfo info;
    info.version=sqlite3_libversion();info.source_id=sqlite3_sourceid();
    char* vfs_name=nullptr;
    check(sqlite3_file_control(db,"main",SQLITE_FCNTL_VFSNAME,&vfs_name));
    std::unique_ptr<char,decltype(&sqlite3_free)> vfs(vfs_name,&sqlite3_free);
    require(vfs_name!=nullptr,"SQLite VFS unavailable");info.vfs=vfs_name;
    for(int i=0;;++i) {
        const auto* option=sqlite3_compileoption_get(i);
        if(!option) break;
        require(i<1024,"SQLite compile options bound");
        info.compile_options.emplace_back(option);
    }
    info.journal_mode=journal;info.synchronous=2;info.wal_autocheckpoint=0;
    return info;
}
} // namespace

struct Baseline::Impl {
    Impl(storage::LedgerLock&& lease,Limits limits):lock(std::move(lease)),limits(limits){}
    storage::LedgerLock lock; // destroyed only after connection and statements
    Limits limits;
    Db db;
    RuntimeInfo info;
    std::unique_ptr<Queries> queries;

    void open(const fs::path& file,bool initial) {
        auto native=utf8_path(file);
        const int flags=SQLITE_OPEN_READWRITE|SQLITE_OPEN_FULLMUTEX|SQLITE_OPEN_NOFOLLOW;
        check(sqlite3_open_v2(native.c_str(),&db.ptr,flags,nullptr));
        require(db.ptr && sqlite3_db_readonly(db.ptr,"main")==0,"SQLite database not writable");
        info=configure(db.ptr,initial);
    }
    void initialize_schema(domain::Amount supply) {
        exec(db.ptr,"BEGIN IMMEDIATE");
        exec(db.ptr,meta_schema);exec(db.ptr,account_schema);exec(db.ptr,receipt_schema);
        exec(db.ptr,"PRAGMA application_id=1279677233");exec(db.ptr,"PRAGMA user_version=1");
        Stmt s(db.ptr,"INSERT INTO ledger_meta(singleton,supply,seq,account_count,mutation_count) VALUES(1,?1,0,1,0)");
        s.integer(1,supply);s.execute();one_changed(db.ptr);s.close();
        Stmt a(db.ptr,"INSERT INTO accounts(id,balance) VALUES(0,?1)");
        a.integer(1,supply);a.execute();one_changed(db.ptr);a.close();
        exec(db.ptr,"COMMIT");
    }
    domain::Decision submit_one(const domain::Mutation& m,Meta& meta) {
        auto& q=*queries;
        if(!domain::valid_mutation(m)) return {Status::invalid_request,std::nullopt,false,false};
        if(const auto prior=find_receipt(q,m.request_id)) {
            if(prior->mutation==m) return {prior->status,prior->sequence,true,false};
            return {Status::id_conflict,prior->sequence,false,false};
        }
        if(meta.mutations>=limits.domain_limits.max_mutations || meta.seq==domain::max_value)
            return {Status::capacity,std::nullopt,false,false};
        auto status=Status::applied;
        if(const auto* c=std::get_if<domain::CreateAccount>(&m.payload)) {
            if(find_account(q,c->account_id)) status=Status::account_exists;
            else if(meta.accounts>=limits.domain_limits.max_accounts) return {Status::capacity,std::nullopt,false,false};
            else { create_account(db.ptr,q,c->account_id,0);++meta.accounts; }
        } else {
            const auto& t=std::get<domain::Transfer>(m.payload);
            const auto from=find_account(q,t.from),to=find_account(q,t.to);
            if(!from || !to) status=Status::account_not_found;
            else if(*from<t.amount) status=Status::insufficient_funds;
            else if(const auto sum=domain::checked_add(*to,t.amount)) {
                set_balance(db.ptr,q,t.from,*from-t.amount);
                set_balance(db.ptr,q,t.to,*sum);
            } else status=Status::balance_overflow;
        }
        ++meta.seq;++meta.mutations;
        store_receipt(db.ptr,q,m,meta.seq,status);
        return {status,meta.seq,false,false};
    }
};
Baseline::Baseline(std::unique_ptr<Impl> impl) noexcept:impl_(std::move(impl)){}
Baseline::~Baseline() noexcept=default;
void Baseline::require_ready() const {
    if(state_!=State::ready || !impl_) throw std::logic_error("SQLite baseline not ready");
}
OpenResult Baseline::initialize(const fs::path& input,domain::Amount supply,Limits limits) {
    validate_limits(limits);
    if(supply==0 || supply>domain::max_value) throw std::invalid_argument("invalid supply");
    const auto requested=directory_path(input);
    if(!fs::is_directory(requested.parent_path()) || !fs::create_directory(requested))
        throw std::invalid_argument("SQLite baseline requires new directory and existing parent");
    const auto directory=fs::canonical(requested);
    no_reparse(directory);
    auto impl=std::make_unique<Impl>(storage::LedgerLock::acquire(directory),limits);
    // Exclusive native file creation prevents an existing database from
    // being accidentally opened by initialization.
    for (const auto* name:{"ledger.sqlite3","ledger.sqlite3-wal","ledger.sqlite3-shm","ledger.sqlite3-journal"}) {
        std::error_code ec;
        const auto st=fs::symlink_status(directory/name,ec);
        if(st.type()!=fs::file_type::not_found || (ec && ec!=std::errc::no_such_file_or_directory))
            throw std::invalid_argument("SQLite initialization file already exists");
    }
    auto fresh=storage::DurableFile::create_new(directory/"ledger.sqlite3");
    fresh.close();
    impl->open(directory/"ledger.sqlite3",true);
    impl->initialize_schema(supply);
    validate_history(impl->db.ptr,limits);
    impl->queries=std::make_unique<Queries>(impl->db.ptr);
    auto ledger=std::unique_ptr<Baseline>(new Baseline(std::move(impl)));
    const auto dir_sync=storage::sync_directory(directory),parent_sync=storage::sync_directory(directory.parent_path());
    return {std::move(ledger),dir_sync,parent_sync};
}
OpenResult Baseline::open_existing(const fs::path& input,Limits limits) {
    validate_limits(limits);
    const auto requested=directory_path(input);
    if(!fs::is_directory(fs::symlink_status(requested))) throw std::invalid_argument("missing SQLite ledger directory");
    no_reparse(requested);
    const auto directory=fs::canonical(requested);
    check_file(directory/"ledger.lock",true);
    auto impl=std::make_unique<Impl>(storage::LedgerLock::acquire(directory),limits);
    check_sidecars(directory,true);
    impl->open(directory/"ledger.sqlite3",false);
    validate_history(impl->db.ptr,limits);
    recovery_barrier(impl->db.ptr);
    impl->queries=std::make_unique<Queries>(impl->db.ptr);
    auto ledger=std::unique_ptr<Baseline>(new Baseline(std::move(impl)));
    const auto dir_sync=storage::sync_directory(directory),parent_sync=storage::sync_directory(directory.parent_path());
    return {std::move(ledger),dir_sync,parent_sync};
}
std::vector<domain::Decision> Baseline::submit_batch(std::span<const domain::Mutation> group) {
    require_ready();
    if(group.empty() || group.size()>impl_->limits.max_group_jobs) throw std::invalid_argument("SQLite group size");
    std::vector<domain::Decision> results;results.reserve(group.size());
    try {
        auto* db=impl_->db.ptr;
        exec(db,"BEGIN IMMEDIATE");
        auto meta=read_meta(impl_->queries->meta,impl_->limits);
        const auto before=meta.seq;
        for(const auto& item:group) results.push_back(impl_->submit_one(item,meta));
        if(meta.seq!=before) {
            auto& update=impl_->queries->update_meta;
            update.integer(1,meta.seq);update.integer(2,meta.accounts);update.integer(3,meta.mutations);
            update.execute();one_changed(db);
        }
        // Even a duplicate-only transaction is allowed to perform no native
        // writes. Do not equate transaction count to physical sync count.
        exec(db,"COMMIT");
        return results; // preallocated, noexcept vector move; no work after COMMIT
    } catch(...) {
        state_=State::poisoned;
        throw;
    }
}
engine::AccountRead Baseline::get_account(domain::AccountId id) {
    require_ready();if(id>domain::max_value) throw std::invalid_argument("invalid account ID");
    try {
        const auto meta=read_meta(impl_->queries->meta,impl_->limits);
        return {id,find_account(*impl_->queries,id),meta.seq};
    } catch(...) { state_=State::poisoned;throw; }
}
engine::OutcomeRead Baseline::get_outcome(const domain::RequestId& id) {
    require_ready();if(!domain::valid_request_id(id)) throw std::invalid_argument("invalid request ID");
    try {
        const auto meta=read_meta(impl_->queries->meta,impl_->limits);
        return {id,find_receipt(*impl_->queries,id),meta.seq};
    } catch(...) { state_=State::poisoned;throw; }
}
domain::LedgerInfo Baseline::get_status() {
    require_ready();
    try {const auto m=read_meta(impl_->queries->meta,impl_->limits);return {m.supply,m.seq,m.accounts,m.mutations};}
    catch(...) {state_=State::poisoned;throw;}
}
const RuntimeInfo& Baseline::runtime_info() const { require_ready();return impl_->info; }
void Baseline::close() {
    if(state_==State::closed) return;
    state_=State::closed;
    auto impl=std::move(impl_);
    if(!impl) return;
    // Local owner destroys remaining statements, DB then lock on exception.
    if(impl->queries) {impl->queries->close();impl->queries.reset();}
    impl->db.close();
}
} // namespace ledgerforge::bench::sqlite
