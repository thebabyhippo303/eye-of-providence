// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "host.h"
#include "native.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
static _Thread_local char loader_error[512];
static void loader_failure(const char *operation) {
  DWORD e=GetLastError(); snprintf(loader_error,sizeof loader_error,"%s failed (Win32 error %lu)",operation,(unsigned long)e);
}
static wchar_t *wide(const char *s) {
  int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s,-1,NULL,0);
  if(!n) return NULL;
  wchar_t *w=malloc((size_t)n*sizeof *w);
  if(w) MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s,-1,w,n);
  return w;
}
void *nimbus_host_dlopen(const char *path,int flags) {
  loader_error[0]=0;
  if(!path || (flags & ~(RTLD_NOW|RTLD_NOLOAD))) { strcpy(loader_error,"Unsupported Windows module load request"); return NULL; }
  wchar_t *w=wide(path); if(!w) { strcpy(loader_error,"Invalid UTF-8 module path"); return NULL; }
  HMODULE h=NULL;
  if(flags & RTLD_NOLOAD) { if(!GetModuleHandleExW(0,w,&h)) loader_failure("GetModuleHandleExW"); }
  else if(!strchr(path,'/') && !strchr(path,'\\')) {
    h=LoadLibraryExW(w,NULL,LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if(!h) loader_failure("LoadLibraryExW");
  } else {
    DWORD n=GetFullPathNameW(w,0,NULL,NULL); wchar_t *full=n?malloc((size_t)n*sizeof *full):NULL;
    if(full && GetFullPathNameW(w,n,full,NULL)) h=nimbus_win_load(full);
    if(!h) loader_failure("LoadLibraryExW"); free(full);
  }
  free(w); return h;
}
void *nimbus_host_dlsym(void *module,const char *symbol) {
  loader_error[0]=0; FARPROC p=GetProcAddress((HMODULE)module,symbol);
  if(!p) loader_failure("GetProcAddress"); return (void*)p;
}
const char *nimbus_host_dlerror(void) { return loader_error[0]?loader_error:NULL; }
int nimbus_host_dlclose(void *module) { return FreeLibrary((HMODULE)module)?0:-1; }
ssize_t nimbus_host_executable(char *out,size_t cap) {
  wchar_t w[32768]; DWORD n=GetModuleFileNameW(NULL,w,32768);
  if(!n || n>=32768 || cap>INT_MAX) { errno=ENAMETOOLONG; return -1; }
  int need=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,w,(int)n,NULL,0,NULL,NULL);
  if(need<=0 || (size_t)need>=cap) { errno=ENAMETOOLONG; return -1; }
  WideCharToMultiByte(CP_UTF8,0,w,(int)n,out,(int)cap,NULL,NULL);
  // Canonical path splitters use '/', which the Windows CRT also accepts.
  for(int i=0;i<need;++i) if(out[i]=='\\') out[i]='/';
  out[need]=0; return need;
}
int nimbus_host_setenv(const char *key,const char *value,int overwrite) {
  if(!overwrite && (getenv(key) || GetEnvironmentVariableA(key,NULL,0)>0)) return 0;
  wchar_t *wk=wide(key), *wv=wide(value?value:"");
  if(wk && wv) SetEnvironmentVariableW(wk,wv);
  free(wk); free(wv);
  int e=_putenv_s(key,value); if(e) errno=e; return e?-1:0;
}
int nimbus_host_mkdir(const char *path,int mode) { (void)mode; return _mkdir(path); }
void nimbus_host_wake32(uint32_t *address) { WakeByAddressSingle(address); }
void nimbus_host_wait32(uint32_t *address,uint32_t expected,const struct timespec *timeout) {
  DWORD ms=INFINITE;
  if(timeout) {
    uint64_t n=(uint64_t)timeout->tv_sec*1000+((uint64_t)timeout->tv_nsec+999999)/1000000;
    ms=n>=INFINITE?INFINITE-1:(DWORD)n;
  }
  WaitOnAddress(address,&expected,sizeof expected,ms);
}
void *nimbus_host_fixed_ram(void *address,size_t bytes) {
  void *p=nimbus_win_reserve(address,bytes);
  if(p && !nimbus_win_commit(p,bytes)) { nimbus_win_release(p); p=NULL; }
  return p;
}
struct tm *nimbus_host_localtime(const time_t *value,struct tm *out) {
  return localtime_s(out,value)==0?out:NULL;
}
char *nimbus_host_fullpath(const char *path,char *out,size_t capacity) {
  wchar_t *w=wide(path); if(!w) { errno=EINVAL; return NULL; }
  DWORD need=GetFullPathNameW(w,0,NULL,NULL);
  wchar_t *full=need?malloc((size_t)need*sizeof *full):NULL;
  DWORD got=full?GetFullPathNameW(w,need,full,NULL):0; free(w);
  if(!got || GetFileAttributesW(full)==INVALID_FILE_ATTRIBUTES) { free(full); errno=ENOENT; return NULL; }
  int n=WideCharToMultiByte(CP_UTF8,0,full,-1,NULL,0,NULL,NULL);
  if(n<=0 || (size_t)n>capacity || capacity>INT_MAX) { free(full); errno=ENAMETOOLONG; return NULL; }
  WideCharToMultiByte(CP_UTF8,0,full,-1,out,(int)capacity,NULL,NULL); free(full);
  for(int i=0;i<n;++i) if(out[i]=='\\') out[i]='/';
  return out;
}
ssize_t nimbus_host_pread(int fd,void *buffer,size_t bytes,int64_t offset) {
  if(offset<0 || bytes>INT_MAX) { errno=EINVAL; return -1; }
  // ReOpenFile creates an independent file object: no seek race and no change
  // to the CRT descriptor's current position. Handles are never cached across
  // descriptor reuse. This correctness-first path can later be amortized.
  HANDLE source=(HANDLE)_get_osfhandle(fd);
  HANDLE file=ReOpenFile(source,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,FILE_FLAG_OVERLAPPED);
  if(file==INVALID_HANDLE_VALUE) { errno=EIO; return -1; }
  OVERLAPPED ov={0}; ov.Offset=(DWORD)offset; ov.OffsetHigh=(DWORD)((uint64_t)offset>>32);
  ov.hEvent=CreateEventW(NULL,TRUE,FALSE,NULL);
  if(!ov.hEvent) { CloseHandle(file); errno=ENOMEM; return -1; }
  DWORD got=0; BOOL ok=ReadFile(file,buffer,(DWORD)bytes,&got,&ov);
  DWORD error=ok?ERROR_SUCCESS:GetLastError();
  if(!ok && error==ERROR_IO_PENDING) { ok=GetOverlappedResult(file,&ov,&got,TRUE); error=ok?ERROR_SUCCESS:GetLastError(); }
  CloseHandle(ov.hEvent); CloseHandle(file);
  if(!ok && error!=ERROR_HANDLE_EOF) { errno=EIO; return -1; }
  return got;
}
int nimbus_host_dladdr(const void *address,NimbusWinDlInfo *info) {
  static _Thread_local char name[32768]; wchar_t w[32768]; HMODULE h=NULL;
  memset(info,0,sizeof *info);
  if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCWSTR)address,&h)) return 0;
  DWORD n=GetModuleFileNameW(h,w,32768); if(!n || n>=32768) return 0;
  int bytes=WideCharToMultiByte(CP_UTF8,0,w,(int)n,name,sizeof name-1,NULL,NULL);
  if(bytes<=0) return 0;
  name[bytes]=0; for(int i=0;i<bytes;++i) if(name[i]=='\\') name[i]='/';
  info->dli_fname=name; info->dli_fbase=h; return 1;
}
