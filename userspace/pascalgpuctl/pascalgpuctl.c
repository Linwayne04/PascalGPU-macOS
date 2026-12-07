/* pascalgpuctl: control path for PascalGPU.kext (firmware chain, reset, status). */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>

/* Firmware installed by firmware/install-firmware.sh (linux-firmware copy,
 * SHA256_01.txt manifest and the generated WPR image). */
#ifndef PP_FW_DIR
#define PP_FW_DIR "/usr/local/share/pascalgpu/firmware"
#endif

/* PascalGPU >= 0.43.0 (same ABI as PascalPost 0.42); fall back to the old class name. */
static io_service_t pascal_service(void) {
  io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalGPU"));
  return s ? s : IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PascalPost"));
}
static io_connect_t g_conn;
static int open_post(void) {
  io_service_t s=pascal_service();
  if (!s) { fprintf(stderr,"PascalGPU service not found\n"); return 2; }
  kern_return_t k=IOServiceOpen(s,mach_task_self(),0,&g_conn); IOObjectRelease(s);
  if(k!=KERN_SUCCESS){fprintf(stderr,"IOServiceOpen failed: 0x%x\n",k);return 1;} return 0;
}
static int status(void) {
  uint64_t out[7]={0}; uint32_t n=7; kern_return_t k=IOConnectCallScalarMethod(g_conn,0,NULL,0,out,&n);
  if(k!=KERN_SUCCESS){fprintf(stderr,"status failed: 0x%x\n",k);return 1;}
  printf("version=0x%llx devinit=%llu pmc_enable=0x%llx command_seq=%llu busy=%llu fw_mask=0x%llx reset=%llu\n",
         (unsigned long long)out[0],(unsigned long long)out[1],(unsigned long long)out[2],
         (unsigned long long)out[3],(unsigned long long)out[4],(unsigned long long)out[5],
         (unsigned long long)out[6]); return 0;
}
static int cfg(const char *s) {
  char *e=NULL; unsigned long long v=strtoull(s,&e,0); if(!e||*e||v>0x1ff){fprintf(stderr,"acr-cfg must be 0..0x1ff\n");return 64;}
  uint64_t in=v,out=0; uint32_t n=1; kern_return_t k=IOConnectCallScalarMethod(g_conn,5,&in,1,&out,&n);
  if(k!=KERN_SUCCESS){fprintf(stderr,"acr-cfg failed: 0x%x\n",k);return 1;} printf("acr-cfg=0x%llx\n",out); return 0;
}
static int reset_gpu(void);
static int fw_all(void);
static int test_id(uint64_t id,const char *name);
static int wpr_load(void);
static int cp_open(void);
static int cp_close(void);
static int prepare(void) {
  /* One controlled, idempotent preparation transaction for NVK and other
   * local compute clients.  Keep the verified order from the Lenovo
   * baseline; each step reuses the same UserClient connection and stops on
   * the first failed security/firmware gate. */
  int r = reset_gpu(); if (r) return r;
  r = fw_all(); if (r) return r;
  r = test_id(7, "scrub"); if (r) return r;
  r = wpr_load(); if (r) return r;
  return cfg("0x1f8");
}
static int property_yes(const char *key) {
  io_service_t service = pascal_service();
  if (!service) return 0;
  CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
  CFTypeRef value = name ? IORegistryEntryCreateCFProperty(service, name,
                                                              kCFAllocatorDefault, 0) : NULL;
  int yes = value && CFGetTypeID(value) == CFStringGetTypeID() &&
            CFStringCompare((CFStringRef)value, CFSTR("Yes"), 0) == kCFCompareEqualTo;
  if (value) CFRelease(value);
  if (name) CFRelease(name);
  IOObjectRelease(service);
  return yes;
}
static int ensure_ready(void) {
  uint64_t out[7] = {0}; uint32_t n = 7;
  kern_return_t k = IOConnectCallScalarMethod(g_conn, 0, NULL, 0, out, &n);
  const uint64_t all_fw = (1ull << 23) - 1;
  if (k == KERN_SUCCESS && n == 7 && out[5] == all_fw && (out[2] & (1ull << 14)) &&
      property_yes("PS-acr-acr-halted") && property_yes("PS-acr-wpr-ok") &&
      !property_yes("PS-scrub-still-required")) {
    printf("ensure-ready reused reset=%llu fw-mask=0x%llx\n",
           (unsigned long long)out[6], (unsigned long long)out[5]);
    return 0;
  }
  printf("ensure-ready running controlled prepare\n");
  int r = prepare();
  if (r) return r;
  /* Leave the device at the clean ACR/SEC2/GR gate.  Do not open and close a
   * transient compute session here: PascalPost deliberately marks a stopped
   * channel as reset-required, so consuming selector 6 in a readiness probe
   * would make the next real Vulkan client fail with kIOReturnNotReady. */
  return 0;
}
static int fw_all(void) {
  const char *man=PP_FW_DIR "/SHA256_01.txt";
  FILE *f=fopen(man,"r"); if(!f){perror(man);return 1;} char line[512],rel[384]; unsigned long size; unsigned loaded=0;
  while(fgets(line,sizeof line,f)) { if(sscanf(line,"%lu %*s ./%383s",&size,rel)!=2) continue;
    char path[768]; snprintf(path,sizeof path,PP_FW_DIR "/%s",rel);
    FILE *b=fopen(path,"rb"); if(!b){fprintf(stderr,"missing %s\n",path);fclose(f);return 2;} if(size>262144){fclose(b);continue;}
    uint8_t *buf=(uint8_t*)malloc((size_t)size); if(!buf){fclose(b);fclose(f);return 1;} if(fread(buf,1,(size_t)size,b)!=(size_t)size){free(buf);fclose(b);fclose(f);return 2;} fclose(b);
    uint64_t out[2]={0}; uint32_t outn=2; kern_return_t k=IOConnectCallMethod(g_conn,2,NULL,0,buf,(size_t)size,out,&outn,NULL,NULL); free(buf);
    if(k!=KERN_SUCCESS){fprintf(stderr,"fw rejected %s: 0x%x\n",rel,k);fclose(f);return 3;} loaded++; fprintf(stdout,"loaded %s slot %llu bytes %llu\n",rel,(unsigned long long)out[0],(unsigned long long)out[1]);
  }
  fclose(f); printf("fw-tutti loaded=%u\n",loaded); return 0;
}
static int wpr_load(void) {
  const char *path=PP_FW_DIR "/wpr_blob_01.bin";
  FILE *f=fopen(path,"rb"); if(!f){perror(path);return 1;} fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET); if(n<=0||n>0x40000){fclose(f);return 2;}
  uint8_t *b=(uint8_t*)malloc((size_t)n); if(!b){fclose(f);return 1;} if(fread(b,1,(size_t)n,f)!=(size_t)n){free(b);fclose(f);return 2;} fclose(f);
  uint64_t out=0; uint32_t outn=1; kern_return_t k=IOConnectCallMethod(g_conn,4,NULL,0,b,(size_t)n,&out,&outn,NULL,NULL); free(b);
  if(k!=KERN_SUCCESS){fprintf(stderr,"wpr failed: 0x%x\n",k);return 3;} printf("wpr loaded bytes=%llu\n",(unsigned long long)out); return 0;
}
static int test_id(uint64_t id,const char *name) { uint64_t out=0; uint32_t n=1; kern_return_t k=IOConnectCallScalarMethod(g_conn,1,&id,1,&out,&n); if(k!=KERN_SUCCESS){fprintf(stderr,"%s failed: 0x%x\n",name,k);return 1;} printf("%s sequence=%llu\n",name,out); return 0; }
static int reset_gpu(void) { uint64_t out=0; uint32_t n=1; kern_return_t k=IOConnectCallScalarMethod(g_conn,3,NULL,0,&out,&n); if(k!=KERN_SUCCESS){fprintf(stderr,"reset failed: 0x%x\n",k);return 1;} printf("reset sequence=%llu\n",out); return 0; }
static int cp_open(void) {
  uint64_t out[2]={0,0}; uint32_t n=2;
  kern_return_t k=IOConnectCallScalarMethod(g_conn,6,NULL,0,out,&n);
  if(k!=KERN_SUCCESS){fprintf(stderr,"cp-open failed: 0x%x\n",k);return 1;}
  printf("cp-open session=%llu sequence=%llu\n",(unsigned long long)out[0],(unsigned long long)out[1]); return 0;
}
static int cp_status(void) {
  uint64_t out[4]={0,0,0,0}; uint32_t n=4;
  kern_return_t k=IOConnectCallScalarMethod(g_conn,9,NULL,0,out,&n);
  if(k!=KERN_SUCCESS){fprintf(stderr,"cp-status failed: 0x%x\n",k);return 1;}
  printf("cp-status session=%llu done=%llu sequence=%llu reset=%llu\n",
         (unsigned long long)out[0],(unsigned long long)out[1],
         (unsigned long long)out[2],(unsigned long long)out[3]); return 0;
}
static int telemetry(void) {
  /* Fixed read-only allowlist mirrored by PascalPost::regRead; no caller
   * supplied BAR0 offset is accepted.  Clock/utilization interpretation is
   * intentionally left raw until a Nouveau-verified GP107 counter mapping is
   * available. */
  static const struct { uint32_t off; const char *name; } r[] = {
    {0x020460,"ptherm-temp"}, {0x009400,"ptimer-0"}, {0x009404,"ptimer-1"},
    {0x132000,"ptrim-132000"}, {0x132004,"ptrim-132004"},
    {0x132008,"ptrim-132008"}, {0x13200c,"ptrim-13200c"},
    {0x137000,"ptrim-137000"}, {0x137004,"ptrim-137004"},
  };
  for (unsigned i=0;i<sizeof(r)/sizeof(r[0]);i++) {
    uint64_t in[2]={r[i].off,1}, v=0; uint32_t on=1; uint32_t word=0; size_t olen=sizeof word;
    kern_return_t k=IOConnectCallMethod(g_conn,10,in,2,NULL,0,&v,&on,&word,&olen);
    if(k!=KERN_SUCCESS){fprintf(stderr,"telemetry %s failed: 0x%x\n",r[i].name,k);return 1;}
    printf("%s=0x%08x\n",r[i].name,word);
  }
  return 0;
}
static int cp_close(void) {
  uint64_t out=0; uint32_t n=1;
  kern_return_t k=IOConnectCallScalarMethod(g_conn,8,NULL,0,&out,&n);
  if(k!=KERN_SUCCESS){fprintf(stderr,"cp-close failed: 0x%x\n",k);return 1;}
  printf("cp-close session=%llu\n",(unsigned long long)out); return 0;
}
static int read_file(const char *path, uint8_t **buf, size_t *len) {
  FILE *f=fopen(path,"rb"); if(!f){perror(path);return 1;}
  if(fseek(f,0,SEEK_END)!=0){fclose(f);return 1;} long n=ftell(f);
  if(n<0 || (unsigned long)n>0x420000u){fprintf(stderr,"job size out of range\n");fclose(f);return 2;}
  if(fseek(f,0,SEEK_SET)!=0){fclose(f);return 1;}
  uint8_t *p=(uint8_t*)malloc((size_t)n); if(!p){fclose(f);return 1;}
  if(fread(p,1,(size_t)n,f)!=(size_t)n){free(p);fclose(f);return 1;} fclose(f);
  *buf=p; *len=(size_t)n; return 0;
}
static uint32_t le32u(const uint8_t *p) { return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static int cp_run(const char *job, const char *out_path) {
  uint8_t *in=NULL; size_t in_len=0; int rr=read_file(job,&in,&in_len); if(rr)return rr;
  if(in_len<128 || le32u(in+0)!=0x424f4a50u || (le32u(in+4)!=1u && le32u(in+4)!=4u) || le32u(in+8)!=in_len || le32u(in+12)!=128u){fprintf(stderr,"invalid .pjob header\n");free(in);return 64;}
  uint32_t ooff=le32u(in+88), olen=le32u(in+92);
  if(!olen || (olen&3u) || ooff>0x400000u || olen>0x400000u-ooff){fprintf(stderr,"invalid .pjob output range\n");free(in);return 64;}
  uint8_t *outbuf=(uint8_t*)calloc(1,olen); if(!outbuf){free(in);return 1;}
  uint64_t scal[4]={0,0,0,0}; uint32_t sn=4; size_t on=olen;
  kern_return_t k=IOConnectCallMethod(g_conn,7,NULL,0,in,in_len,scal,&sn,outbuf,&on);
  if(k!=KERN_SUCCESS){fprintf(stderr,"cp-run failed: 0x%x\n",k);free(in);free(outbuf);return 1;}
  if(on!=olen){fprintf(stderr,"cp-run returned %zu bytes, expected %u\n",on,olen);free(in);free(outbuf);return 1;}
  FILE *f=fopen(out_path,"wb"); if(!f){perror(out_path);free(in);free(outbuf);return 1;}
  size_t wrote=fwrite(outbuf,1,olen,f); fclose(f); free(in); free(outbuf);
  if(wrote!=olen){fprintf(stderr,"short output write\n");return 1;}
  printf("cp-run output=%u gpu-ns=%llu status=%llu sequence=%llu wait-ms=%llu\n",
         olen,(unsigned long long)scal[0],(unsigned long long)scal[1],
         (unsigned long long)scal[2],(unsigned long long)scal[3]); return 0;
}
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec; }
static int cp_stress(const char *name, unsigned count, const char *job, const char *out_path) {
  uint8_t *in=NULL; size_t in_len=0; int rr=read_file(job,&in,&in_len); if(rr)return rr;
  if(in_len<128 || le32u(in+0)!=0x424f4a50u || le32u(in+8)!=in_len){fprintf(stderr,"invalid .pjob header\n");free(in);return 64;}
  uint32_t ooff=le32u(in+88), olen=le32u(in+92); if(!olen || (olen&3u) || ooff>0x400000u || olen>0x400000u-ooff){fprintf(stderr,"invalid .pjob output range\n");free(in);return 64;}
  uint8_t *outbuf=(uint8_t*)calloc(1,olen); if(!outbuf){free(in);return 1;}
  unsigned failures=0; uint64_t total_gpu=0,last_gpu=0, t0=mono_ns();
  for(unsigned i=0;i<count;i++) { uint64_t scal[4]={0,0,0,0}; uint32_t sn=4; size_t on=olen; kern_return_t k=IOConnectCallMethod(g_conn,7,NULL,0,in,in_len,scal,&sn,outbuf,&on); if(k!=KERN_SUCCESS || on!=olen){failures++;} else {last_gpu=scal[0]; total_gpu+=scal[0];} }
  uint64_t elapsed=mono_ns()-t0; FILE *f=fopen(out_path,"wb"); if(!f){perror(out_path);free(in);free(outbuf);return 1;} size_t wrote=fwrite(outbuf,1,olen,f); fclose(f); free(in); free(outbuf); if(wrote!=olen)return 1;
  printf("%s count=%u failures=%u elapsed-ms=%llu avg-us=%llu gpu-ns-total=%llu last-gpu-ns=%llu\n",name,count,failures,(unsigned long long)(elapsed/1000000ull),(unsigned long long)(count?elapsed/count/1000ull:0),(unsigned long long)total_gpu,(unsigned long long)last_gpu);
  return failures?1:0;
}
int main(int argc,char **argv){if(argc<2){fprintf(stderr,"usage: %s status | telemetry | prepare | ensure-ready | fw-tutti | wpr | acr-cfg <flags> | scrub | test-acr | test-fecs | test-golden | test-grch | test-cp | test-mt | test-mt-{1,32,64,128,256,1024,16384} | test-mt-{minwrite,index,read} | test-gr | reset | cp-open | cp-status | cp-close | cp-run <job.pjob> <output.bin> | cp-stress-{101,1000,10000} <job.pjob> <output.bin>\n",argv[0]);return 64;} int r=open_post();if(r)return r; if(!strcmp(argv[1],"status"))r=status(); else if(!strcmp(argv[1],"telemetry")&&argc==2)r=telemetry(); else if(!strcmp(argv[1],"prepare")&&argc==2)r=prepare(); else if(!strcmp(argv[1],"ensure-ready")&&argc==2)r=ensure_ready(); else if(!strcmp(argv[1],"fw-tutti"))r=fw_all(); else if(!strcmp(argv[1],"wpr"))r=wpr_load(); else if(!strcmp(argv[1],"acr-cfg")&&argc==3)r=cfg(argv[2]); else if(!strcmp(argv[1],"scrub"))r=test_id(7,"scrub"); else if(!strcmp(argv[1],"test-acr"))r=test_id(8,"acr"); else if(!strcmp(argv[1],"test-fecs"))r=test_id(10,"fecs"); else if(!strcmp(argv[1],"test-golden"))r=test_id(11,"golden"); else if(!strcmp(argv[1],"test-grch"))r=test_id(12,"grch"); else if(!strcmp(argv[1],"test-cp"))r=test_id(13,"cp"); else if(!strcmp(argv[1],"test-mt"))r=test_id(14,"mt"); else if(!strcmp(argv[1],"test-mt-1"))r=test_id(17,"mt-1"); else if(!strcmp(argv[1],"test-mt-32"))r=test_id(18,"mt-32"); else if(!strcmp(argv[1],"test-mt-64"))r=test_id(19,"mt-64"); else if(!strcmp(argv[1],"test-mt-128"))r=test_id(20,"mt-128"); else if(!strcmp(argv[1],"test-mt-256"))r=test_id(21,"mt-256"); else if(!strcmp(argv[1],"test-mt-1024"))r=test_id(22,"mt-1024"); else if(!strcmp(argv[1],"test-mt-16384"))r=test_id(23,"mt-16384"); else if(!strcmp(argv[1],"test-mt-minwrite"))r=test_id(24,"mt-minwrite"); else if(!strcmp(argv[1],"test-mt-index"))r=test_id(25,"mt-index"); else if(!strcmp(argv[1],"test-mt-read"))r=test_id(26,"mt-read"); else if(!strcmp(argv[1],"test-gr"))r=test_id(6,"gr"); else if(!strcmp(argv[1],"reset"))r=reset_gpu(); else if(!strcmp(argv[1],"cp-open")&&argc==2)r=cp_open(); else if(!strcmp(argv[1],"cp-status")&&argc==2)r=cp_status(); else if(!strcmp(argv[1],"cp-close")&&argc==2)r=cp_close(); else if(!strcmp(argv[1],"cp-run")&&argc==4)r=cp_run(argv[2],argv[3]); else if(argc==4 && !strcmp(argv[1],"cp-stress-101"))r=cp_stress("cp-stress-101",101,argv[2],argv[3]); else if(argc==4 && !strcmp(argv[1],"cp-stress-1000"))r=cp_stress("cp-stress-1000",1000,argv[2],argv[3]); else if(argc==4 && !strcmp(argv[1],"cp-stress-10000"))r=cp_stress("cp-stress-10000",10000,argv[2],argv[3]); else r=64; IOServiceClose(g_conn); return r;}
