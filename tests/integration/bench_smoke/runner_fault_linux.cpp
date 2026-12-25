// Test-only linker wrapper: fail the first timed LedgerForge commit in the
// smoke workload (2 accounts, 5 setup records, no warmup, group=1).
#include <cerrno>
#include <cstdio>
#include <string_view>
#include <unistd.h>
namespace {
unsigned wal_syncs=0;
bool fail(int fd) {
    char link[64],name[4096];
    const auto len=std::snprintf(link,sizeof(link),"/proc/self/fd/%d",fd);
    if(len<=0 || static_cast<std::size_t>(len)>=sizeof(link))return false;
    const auto n=::readlink(link,name,sizeof(name));
    if(n<=0||!std::string_view(name,static_cast<std::size_t>(n)).ends_with("/ledger.wal"))return false;
    if(++wal_syncs==7){errno=EIO;return true;}
    return false;
}
}
extern "C" int __real_fsync(int);
extern "C" int __real_fdatasync(int);
extern "C" int __wrap_fsync(int fd){return fail(fd)?-1:__real_fsync(fd);}
extern "C" int __wrap_fdatasync(int fd){return fail(fd)?-1:__real_fdatasync(fd);}
