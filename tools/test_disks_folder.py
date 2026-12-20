#!/usr/bin/env python3
"""Native regression of actual disks.c list_folder with ASan and UBSan.

All 256 possible dirent name lengths, plus filtering and failure cases.
No SDK or hardware needed.
"""
from __future__ import annotations
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

DISKS="components/emu/disks.c"

HARNESS_HEAD=r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MAX_IMAGES 4
#define DT_DIR 4
#define DT_REG 8
struct dirent { unsigned char d_type; char d_name[256]; };
typedef struct { int pos; } DIR;
static DIR mock_dir;
static struct dirent entries[4];
static int entry_count, alloc_count, open_count, close_count;
static size_t alloc_size;
static bool fail_alloc, fail_open;
static struct { bool folders; } s_cfg = { true };

static DIR *opendir(const char *p) {
    (void)p; ++open_count; mock_dir.pos=0;
    return fail_open?NULL:&mock_dir;
}
static struct dirent *readdir(DIR *d) {
    assert(d==&mock_dir);
    return d->pos<entry_count?&entries[d->pos++]:NULL;
}
static int closedir(DIR *d) { assert(d==&mock_dir); ++close_count; return 0; }
static bool is_image(const char *s) {
    return strstr(s,".img")!=NULL || strstr(s,".rom")!=NULL;
}
static bool is_cart(const char *s) { return strstr(s,".rom")!=NULL; }
static bool listed_cart(const char *s) { return strcmp(s,"hidden.rom")!=0; }
static void *test_malloc(size_t n) {
    ++alloc_count;alloc_size=n;
    return fail_alloc?NULL:malloc(n);
}
static char *test_strdup(const char *s) {
    size_t n=strlen(s)+1;
    char *p=test_malloc(n);
    if(p)memcpy(p,s,n);
    return p;
}
#define malloc test_malloc
#define strdup test_strdup
'''
HARNESS_TAIL=r'''
#undef malloc
#undef strdup
static void reset(void) {
    entry_count=1;alloc_count=open_count=close_count=0;alloc_size=0;
    fail_alloc=fail_open=false;s_cfg.folders=true;
    memset(entries,0,sizeof(entries));
}
static void name(int i,unsigned type,const char *s) {
    entries[i].d_type=type;
    assert(strlen(s)<sizeof(entries[i].d_name));
    memcpy(entries[i].d_name,s,strlen(s)+1);
}
int main(void) {
    assert(DISKS_NAME_LEN>2 && DISKS_NAME_LEN<=256);
    int tested=0;
    for(size_t len=0;len<=255;len++){
        reset();
        memset(entries[0].d_name,'a',len);
        entries[0].d_name[len]='\0';
        entries[0].d_type=DT_DIR;
        char *list[MAX_IMAGES]={0};
        int n=list_folder("folder",false,list,0);
        bool accept=len<(size_t)(DISKS_NAME_LEN-2);
        assert(n==(int)accept && open_count==1 && close_count==1);
        assert(alloc_count==(int)accept);
        if(accept){
            assert(alloc_size==len+2 && list[0]!=NULL);
            assert(memcmp(list[0],entries[0].d_name,len)==0);
            assert(list[0][len]=='/' && list[0][len+1]=='\0');
            assert(strlen(list[0])==len+1);
            free(list[0]);
        } else assert(list[0]==NULL);
        tested++;
    }
    {
        char *list[MAX_IMAGES]={0};
        reset();name(0,DT_DIR,"dir");fail_alloc=true;
        assert(list_folder("folder",false,list,0)==0 && !list[0] && alloc_count==1);
        reset();name(0,DT_DIR,".hidden");
        assert(list_folder("folder",false,list,0)==0 && alloc_count==0);
        reset();name(0,DT_DIR,"dir");s_cfg.folders=false;
        assert(list_folder("folder",false,list,0)==0 && alloc_count==0);
        reset();name(0,DT_DIR,"dir");
        assert(list_folder("folder",true,list,0)==0 && alloc_count==0);
        reset();name(0,DT_REG,"disk.img");
        assert(list_folder("folder",false,list,0)==1 && !strcmp(list[0],"disk.img"));free(list[0]);list[0]=NULL;
        reset();name(0,DT_REG,"cart.rom");
        assert(list_folder("folder",true,list,0)==1 && !strcmp(list[0],"cart.rom"));free(list[0]);list[0]=NULL;
        reset();name(0,DT_REG,"hidden.rom");
        assert(list_folder("folder",true,list,0)==0 && alloc_count==0);
        reset();name(0,DT_DIR,"dir");fail_open=true;
        assert(list_folder("folder",false,list,0)==0 && alloc_count==0 && close_count==0);
        reset();name(0,DT_DIR,"dir");
        assert(list_folder("folder",false,list,MAX_IMAGES)==MAX_IMAGES && alloc_count==0);
        tested+=9;
    }
    printf("DISKS_FOLDER_TESTS_PASSED=%d/265\n",tested);
    return 0;
}
'''


def test_disks(runtime,source,evidence,cc):
    match=re.search(r"(?ms)^static int list_folder\([^\n]*\)\n\{.*?^\}",source)
    if not match:
        raise RuntimeError("Cannot extract actual list_folder")
    definitions=set()
    for path in [runtime/DISKS,* (runtime/"components/emu/include").rglob("*.h")]:
        for match_len in re.finditer(r"(?m)^\s*#\s*define\s+DISKS_NAME_LEN\s+\(?([0-9]+)\)?\b",
                                    path.read_text(errors="replace")):
            definitions.add(int(match_len.group(1)))
    if len(definitions)!=1:
        raise RuntimeError(f"Cannot identify DISKS_NAME_LEN: {definitions}")
    limit=definitions.pop()
    case=Path(tempfile.mkdtemp(prefix="disks-native.",dir=evidence))
    src=case/"harness.c";exe=case/"harness"
    src.write_text(HARNESS_HEAD+"\n"+match.group(0)+"\n"+HARNESS_TAIL)
    compiler=shutil.which(cc)
    if compiler is None:raise RuntimeError(f"Native compiler unavailable: {cc}")
    subprocess.run([compiler,"-std=gnu17","-Os","-g","-Wall","-Wextra","-Werror",
                    "-fsanitize=address,undefined","-fno-sanitize-recover=all","-fno-pie","-no-pie",
                    f"-DDISKS_NAME_LEN={limit}",str(src),"-o",str(exe)],check=True,timeout=60)
    out=subprocess.check_output([str(exe)],env=dict(os.environ,ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                             UBSAN_OPTIONS="halt_on_error=1"),text=True,timeout=30)
    if out.strip()!="DISKS_FOLDER_TESTS_PASSED=265/265":raise RuntimeError("Unexpected disks test result")
    print(f"DISKS_NAME_LEN={limit}",flush=True)
    print(out,end="",flush=True)



def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo",type=Path,default=Path(__file__).resolve().parents[1])
    parser.add_argument("--cc",default=os.environ.get("CC","gcc"))
    args=parser.parse_args()
    tree=args.repo.resolve(strict=True)
    path=tree/DISKS
    before=path.read_bytes()
    with tempfile.TemporaryDirectory(prefix="disks-folder-") as tmp:
        try:
            test_disks(tree,before.decode(),Path(tmp),args.cc)
        finally:
            if path.read_bytes()!=before:
                raise RuntimeError("disks.c source changed during test")
    print("DISKS_FOLDER_REGRESSION_OK",flush=True)
    return 0

if __name__=="__main__":
    try:sys.exit(main())
    except (RuntimeError,OSError,subprocess.SubprocessError) as exc:
        print(f"ERROR: {exc}",file=sys.stderr,flush=True)
        sys.exit(1)
