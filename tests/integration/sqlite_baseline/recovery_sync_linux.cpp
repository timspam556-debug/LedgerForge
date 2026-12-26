#include "baseline.hpp"
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <poll.h>
#include <csignal>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace fs=std::filesystem;
using namespace ledgerforge;
using bench::sqlite::Baseline;

namespace {
bool arm=false, count_sync=false, fail_data=false, fail_database_only=false;
int marker_fd=-1, files=0, databases=0, dirs=0;
#define CHECK(...) do{if(!(__VA_ARGS__)){std::cerr<<__FILE__<<':'<<__LINE__<<": " #__VA_ARGS__<<'\n';throw std::runtime_error("recovery sync test failure");}}while(false)
enum class Target { other, wal, database };
Target target(int fd) {
    char link[64],name[4096];
    const auto len=std::snprintf(link,sizeof(link),"/proc/self/fd/%d",fd);
    if(len<=0 || static_cast<std::size_t>(len)>=sizeof(link)) return Target::other;
    const auto n=::readlink(link,name,sizeof(name));
    if(n<=0) return Target::other;
    const std::string_view path(name,static_cast<std::size_t>(n));
    if(path.ends_with("/ledger.sqlite3-wal")) return Target::wal;
    if(path.ends_with("/ledger.sqlite3")) return Target::database;
    return Target::other;
}
bool before_sync(int fd) {
    const auto kind=target(fd);
    if(arm && kind==Target::wal) {
        const char marker='W';
        if(::write(marker_fd,&marker,1)!=1) _exit(91);
        // Positive boundary handshake; only the parent can terminate the
        // paused child. No sleep or guessed elapsed time as proof.
        for(;;) ::pause();
    }
    if(count_sync) {
        if(kind==Target::other) ++dirs;
        else {++files;if(kind==Target::database) ++databases;}
    }
    if((fail_data && kind!=Target::other) || (fail_database_only && kind==Target::database)) {errno=EIO;return false;}
    return true;
}
class Root {
public:
    Root() {
        const auto token=std::chrono::steady_clock::now().time_since_epoch().count();
        for(int i=0;i<100;++i) {
            path=fs::temp_directory_path()/("lf-sqlite-sync-"+std::to_string(token)+"-"+std::to_string(i));
            if(fs::create_directory(path)) return;
        }
        throw std::runtime_error("fixture root");
    }
    ~Root(){std::error_code ec;fs::remove_all(path,ec);}
    fs::path path;
};
class Child {
public:
    explicit Child(pid_t child):pid_(child){}
    ~Child(){if(pid_>0){(void)::kill(pid_,SIGKILL);int st=0;while(::waitpid(pid_,&st,0)<0&&errno==EINTR){}}}
    void kill_and_wait() {
        int status=0;
        CHECK(::waitpid(pid_,&status,WNOHANG)==0);
        CHECK(::kill(pid_,SIGKILL)==0);
        const auto pid=pid_;
        pid_t got;
        do{got=::waitpid(pid,&status,0);}while(got<0&&errno==EINTR);
        CHECK(got==pid);pid_=-1;
        CHECK(WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL);
    }
private:pid_t pid_;
};
domain::RequestId rid(unsigned key){domain::RequestId id{};id.back()=static_cast<std::byte>(key);return id;}
}
extern "C" int __real_fsync(int);
extern "C" int __real_fdatasync(int);
extern "C" int __wrap_fsync(int fd){return before_sync(fd)?__real_fsync(fd):-1;}
extern "C" int __wrap_fdatasync(int fd){return before_sync(fd)?__real_fdatasync(fd):-1;}

namespace {
const domain::Mutation create{rid(1),domain::CreateAccount{1}};
const domain::Mutation funding{rid(2),domain::Transfer{0,1,7}};
void crash_at_commit(const fs::path& path) {
    auto initialized=Baseline::initialize(path,100);initialized.ledger->close();
    int pipefd[2];CHECK(::pipe(pipefd)==0);
    const auto pid=::fork();
    if(pid<0){::close(pipefd[0]);::close(pipefd[1]);throw std::runtime_error("fork failed");}
    if(pid==0) {
        ::close(pipefd[0]);marker_fd=pipefd[1];
        try {
            auto opened=Baseline::open_existing(path);
            // Establish the WAL in this connection before arming. Otherwise
            // the first WAL-header sync could precede any target frame.
            if(opened.ledger->submit_batch(std::array{create})!=
               (std::vector<domain::Decision>{{domain::Status::applied,1,false,false}})) _exit(90);
            const char acknowledged='A';
            if(::write(marker_fd,&acknowledged,1)!=1) _exit(91);
            arm=true;
            (void)opened.ledger->submit_batch(std::array{funding});
        } catch(...) { _exit(92); }
        _exit(93);
    }
    Child child(pid);::close(pipefd[1]);
    const auto marker=[&](char expected) {
        pollfd observed{pipefd[0],POLLIN,0};
        const auto result=::poll(&observed,1,10000);
        char actual=0;
        return result==1&&(observed.revents&POLLIN)&&::read(pipefd[0],&actual,1)==1&&actual==expected;
    };
    const bool acknowledged=marker('A');
    const bool paused=acknowledged&&marker('W');
    ::close(pipefd[0]);
    CHECK(acknowledged&&paused);
    child.kill_and_wait();
}
}
int main() {
    try {
        Root root;
        const auto healthy=root.path/"healthy";
        crash_at_commit(healthy);
        files=databases=dirs=0;count_sync=true;
        auto reopened=Baseline::open_existing(healthy);
        count_sync=false;
        CHECK(files>0 && databases>0 && dirs>=2);
        // Under this specific native process/page-cache fixture, actual
        // WAL commit bytes were complete before the killed sync call.
        CHECK(reopened.ledger->get_status().sequence==2);
        CHECK(reopened.ledger->get_account(0).balance==93 && reopened.ledger->get_account(1).balance==7);
        CHECK(reopened.ledger->get_outcome(rid(1)).receipt==(domain::Receipt{create,domain::Status::applied,1}));
        CHECK(reopened.ledger->submit_batch(std::array{funding})==
              (std::vector<domain::Decision>{{domain::Status::applied,2,true,false}}));
        reopened.ledger->close();

        // Separate native crash fixture injects failure in a real data sync
        // during reopen. No ready object/receipt may escape. The pending
        // unacknowledged target may remain or disappear after this fault;
        // the earlier confirmed create must survive and exact retry converge.
        const auto failure=root.path/"failure";
        crash_at_commit(failure);
        bool failed=false;fail_data=true;count_sync=true;files=databases=dirs=0;
        try{(void)Baseline::open_existing(failure);}catch(const std::exception&){failed=true;}
        fail_data=false;count_sync=false;
        CHECK(failed && files>0);
        files=databases=dirs=0;count_sync=true;
        auto recovered=Baseline::open_existing(failure);count_sync=false;
        CHECK(databases>0 && dirs>=2);
        CHECK(recovered.ledger->get_outcome(rid(1)).receipt==(domain::Receipt{create,domain::Status::applied,1}));
        const auto seq=recovered.ledger->get_status().sequence;
        CHECK(seq==1 || seq==2);
        CHECK(recovered.ledger->submit_batch(std::array{funding})==
              (std::vector<domain::Decision>{{domain::Status::applied,2,seq==2,false}}));
        CHECK(recovered.ledger->get_status().sequence==2 && recovered.ledger->get_account(1).balance==7);
        recovered.ledger->close();

        // No-work reopen after last-close checkpoint still performs a real
        // main DB sync, and even that unconditional barrier can fail.
        files=databases=dirs=0;count_sync=true;fail_database_only=true;failed=false;
        try{(void)Baseline::open_existing(healthy);}catch(const std::exception&){failed=true;}
        count_sync=false;fail_database_only=false;
        CHECK(failed&&databases>0);
        files=databases=dirs=0;count_sync=true;
        auto clean=Baseline::open_existing(healthy);count_sync=false;
        CHECK(databases>0 && dirs>=2 && clean.ledger->get_status().sequence==2);
        CHECK(clean.ledger->get_outcome(rid(2)).receipt==(domain::Receipt{funding,domain::Status::applied,2}));
        clean.ledger->close();
        std::cout<<"SQLite native recovery data barrier pass (process kill only)\n";
    } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
