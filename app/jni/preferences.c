// Atomic publication of complete guest defaults where Android denies hard links.
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

JNIEXPORT jint JNICALL
Java_dev_idroid_panel_GuestPreferenceDefaults_renameNoReplace(
    JNIEnv *env, jclass unused, jstring source, jstring destination) {
  (void)unused;
  const char *from = (*env)->GetStringUTFChars(env, source, NULL);
  if (!from) return ENOMEM;
  const char *to = (*env)->GetStringUTFChars(env, destination, NULL);
  if (!to) {
    (*env)->ReleaseStringUTFChars(env, source, from);
    return ENOMEM;
  }
  int result = syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE);
  int error = result < 0 ? errno : 0;
  (*env)->ReleaseStringUTFChars(env, destination, to);
  (*env)->ReleaseStringUTFChars(env, source, from);
  return error;
}
