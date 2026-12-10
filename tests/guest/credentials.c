// XNU's settid override is per thread. KAUTH_UID_NONE reverts it regardless of gid;
// the process, rather than the assumed identity, must still be privileged.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int pthread_setugid_np(uid_t, gid_t);
int pthread_getugid_np(uid_t*, gid_t*);

// XNU sys/kauth.h defines these as ~0 - 100. They are not (uid_t)-1.
static const uid_t kUidNone = (uid_t)-101;
static const gid_t kGidNone = (gid_t)-101;

static int bad;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int ready, dropped;

static void expect(int held, const char* what) {
  if (!held) { printf("FAILED: %s (errno %d)\n", what, errno); ++bad; }
}

static int root(void) {
  return getuid() == 0 && geteuid() == 0 && getgid() == 0 && getegid() == 0;
}

static int no_override(void) {
  uid_t uid = 12345;
  gid_t gid = 67890;
  errno = 0;
  return pthread_getugid_np(&uid, &gid) == -1 && errno == ESRCH && uid == 12345 && gid == 67890;
}

static void* process_identity(void* unused) {
  (void)unused;
  return (void*)(long)(!root() || !no_override());
}

static void* lose_privilege(void* unused) {
  (void)unused;
  int assumed = pthread_setugid_np(33, 33);
  pthread_mutex_lock(&lock);
  ready = 1;
  pthread_cond_signal(&changed);
  while (!dropped) pthread_cond_wait(&changed, &lock);
  pthread_mutex_unlock(&lock);
  errno = 0;
  int r = pthread_setugid_np(kUidNone, 0);
  return (void*)(long)(assumed != 0 || r != -1 || errno != EPERM);
}

int main(void) {
  if (!root()) { puts("FAILED: test needs a root guest process"); return 1; }
  expect(no_override(), "gettid leaves outputs untouched without an override");
  errno = 0;
  expect(pthread_getugid_np(NULL, NULL) == -1 && errno == ESRCH,
         "gettid checks for an override before inspecting output pointers");
  errno = 0;
  expect(pthread_setugid_np(kUidNone, kGidNone) == -1 && errno == EPERM,
         "revert without an override is denied");
  expect(pthread_setugid_np(33, 33) == 0, "assume unprivileged identity");
  expect(getuid() == 33 && geteuid() == 33 && getgid() == 33 && getegid() == 33,
         "all four visible IDs follow the thread override");
  uid_t uid = 0;
  gid_t gid = 0;
  expect(pthread_getugid_np(&uid, &gid) == 0 && uid == 33 && gid == 33,
         "gettid reports the assumed real IDs");

  pthread_t thread;
  void* answer = (void*)1;
  int created = pthread_create(&thread, NULL, process_identity, NULL);
  expect(created == 0, "create independent thread");
  if (!created) {
    pthread_join(thread, &answer);
    expect(answer == NULL, "new thread uses process credentials");
  }

  fflush(stdout);
  pid_t child = fork();
  expect(child >= 0, "fork under a thread override");
  if (child == 0) _exit(root() && no_override() ? 0 : 1);
  if (child > 0) {
    int status = 0;
    expect(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "fork child inherits process credentials");
  }

  errno = 0;
  expect(pthread_setugid_np(501, 20) == -1 && errno == EPERM, "nested identity is denied");
  errno = 0;
  expect(pthread_setugid_np((uid_t)-1, (gid_t)-1) == -1 && errno == EPERM,
         "-1 is not the KAUTH revert sentinel and cannot bypass no-nesting");
  // The observed MobileInstallationHelperService regression: its actual restore
  // call passes (0xffffff9b, 0xffffff9b), not (-1, -1).
  expect(pthread_setugid_np(kUidNone, kGidNone) == 0, "revert using the actual KAUTH sentinels");
  expect(root(), "root IDs restored");
  expect(no_override(), "gettid no longer reports an identity after revert");
  expect(pthread_setugid_np(33, 33) == 0, "assume identity for ignored-gid check");
  expect(pthread_setugid_np(kUidNone, 0) == 0 && root(), "revert with a non-sentinel gid");
  expect(pthread_setugid_np(501, 20) == 0, "assume another identity after reverting");
  expect(pthread_setugid_np(kUidNone, 1234) == 0 && root(), "revert ignores any gid");

  created = pthread_create(&thread, NULL, lose_privilege, NULL);
  expect(created == 0, "create privilege-loss worker");
  if (!created) {
    pthread_mutex_lock(&lock);
    while (!ready) pthread_cond_wait(&changed, &lock);
    expect(setuid(501) == 0 && geteuid() == 501, "process drops root privilege");
    dropped = 1;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, &answer);
    expect(answer == NULL, "revert is denied after the process loses privilege");
  }
  puts(bad ? "FAILED" : "done");
  return bad != 0;
}
