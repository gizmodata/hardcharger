// Linux test fixture. Affinity alone does not change libstdc++'s hardware_concurrency().
#define _GNU_SOURCE
#include <dlfcn.h>
#include <sys/sysinfo.h>
#include <unistd.h>

int get_nprocs(void) { return 4; }
int get_nprocs_conf(void) { return 4; }

long sysconf(int name) {
  if (name == _SC_NPROCESSORS_ONLN || name == _SC_NPROCESSORS_CONF) return 4;
  long (*system_sysconf)(int) = (long (*)(int))dlsym(RTLD_NEXT, "sysconf");
  return system_sysconf(name);
}
