/* SPDX-License-Identifier: GPL-3.0-only */
#include "../sync.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static const char manifest[]="native=A:\\DCIM\\100NCZ_8\\DSC_0001.JPG\nsize=1169905\nuuid=19FEF38C-CA15-4047-D02B-A6A72CC4A198\nvolume_generation=1\n";
static const char manifest_100live[]="native=A:\\DCIM\\100NCZ_8\\DSC_0001.JPG\nsize=1169905\nuuid=19FEF38C-CA15-4047-D02B-A6A72CC4A198\nvolume_generation=1\nmov=A:\\DCIM\\100LIVE_\\DSC_0001.MOV\n";
typedef struct {
    unsigned jpg,nef,protected_members,ready_calls,read_calls,group_calls,mutations,yields;
    unsigned exists[4],readonly[4],remove_order[4],removes,dir_removed;
    int unreadable,manifest_bad,group_error,fail_dir,fail_file,change_after,layout_100live;
    uint64_t epoch;char volume;
} Card;
static int index_of(const Card *s,const char *path){
    static const char *const legacy_names[]={"A:\\LIVE\\100NCZ_8\\DSC_0001.JPG","A:\\LIVE\\100NCZ_8\\DSC_0001.MOV",
        "A:\\LIVEDATA\\100NCZ_8\\DSC_0001.LVP","A:\\LIVEDATA\\100NCZ_8\\DSC_0001.MAN"};
    static const char *const live100_names[]={"A:\\DCIM\\100LIVE_\\DSC_0001.JPG","A:\\DCIM\\100LIVE_\\DSC_0001.MOV",
        "A:\\LIVEDATA\\100NCZ_8\\DSC_0001.LVP","A:\\LIVEDATA\\100NCZ_8\\DSC_0001.MAN"};
    const char *const *names=s->layout_100live?live100_names:legacy_names;
    for(unsigned i=0;i<4;i++)if(!strcmp(path,names[i]))return (int)i;
    assert(0&&"non-allowlisted path reached mutation adapter");return -1;
}
static int ready(void*v,char drive,uint64_t gen){Card*s=v;s->ready_calls++;assert(drive==s->volume);if(s->change_after&&s->mutations>=(unsigned)s->change_after)return -1;return s->unreadable||gen!=s->epoch?-1:0;}
static int read_manifest(void*v,const char*p,void*out,size_t cap,size_t *n){
    Card*s=v;s->read_calls++;assert(index_of(s,p)==3);if(s->manifest_bad||!s->exists[3])return -1;
    const char *src=s->layout_100live?manifest_100live:manifest;
    size_t len=strlen(src);assert(cap>=len);memcpy(out,src,len);*n=len;return 0;
}
static int native_group(void*v,const char*p,unsigned *members,unsigned *protect){Card*s=v;s->group_calls++;assert(!strcmp(p,"A:\\DCIM\\100NCZ_8\\DSC_0001.JPG"));if(s->group_error)return -1;*members=s->jpg+s->nef;*protect=s->protected_members;return 0;}
static int remove_file(void*v,const char*p){Card*s=v;int i=index_of(s,p);s->mutations++;assert(!s->jpg&&!s->nef);if(i==s->fail_file)return -1;assert(!s->readonly[i]);if(s->exists[i]){s->remove_order[s->removes++]=(unsigned)i;s->exists[i]=0;}return 0;}
static int remove_dir(void*v,const char*p){(void)v;(void)p;assert(0&&"flat layout never removes directories");return -1;}
static int readonly(void*v,const char*p,int ro){Card*s=v;int i=index_of(s,p);s->mutations++;s->readonly[i]=(unsigned)ro;return 0;}
static void sync_yield(void*v){((Card*)v)->yields++;}
static Card fresh(void){Card s={.exists={1,1,1,1},.epoch=1,.volume='A',.fail_file=-1};return s;}
static LiveSyncOps ops(Card*s){LiveSyncOps o={s,ready,read_manifest,native_group,remove_file,remove_dir,readonly,sync_yield};return o;}
static void manifest_test(void){
    assert(sizeof(LiveManifest)==120u);
    assert(offsetof(LiveManifest,native_path)==0u&&offsetof(LiveManifest,uuid)==64u&&
           offsetof(LiveManifest,layout_100live)==101u&&offsetof(LiveManifest,native_size)==104u&&
           offsetof(LiveManifest,volume_generation)==112u);

    /* Legacy 4-line manifest -> layout_100live == 0 */
    LiveManifest m;char dir[64];
    assert(live_manifest_parse(manifest,sizeof manifest-1,&m)==0);
    assert(m.layout_100live==0u&&m.native_size==1169905&&m.volume_generation==1);
    assert(live_sync_directory(dir,m.native_path)==0&&!strcmp(dir,"A:\\LIVEDATA\\100NCZ_8\\DSC_0001"));
    static const char *const want_legacy[]={"A:\\LIVE\\100NCZ_8\\DSC_0001.JPG","A:\\LIVE\\100NCZ_8\\DSC_0001.MOV",
        "A:\\LIVEDATA\\100NCZ_8\\DSC_0001.LVP","A:\\LIVEDATA\\100NCZ_8\\DSC_0001.MAN"};
    for(unsigned k=0;k<4;k++){
        char f[64];
        assert(live_sync_file(f,m.native_path,k)==0&&!strcmp(f,want_legacy[k]));
        assert(live_manifest_file(f,&m,k)==0&&!strcmp(f,want_legacy[k]));
    }
    {char f[64];assert(live_sync_file(f,m.native_path,4)==-1);assert(live_manifest_file(f,&m,4)==-1);
     assert(live_sync_file(f,"A:\\DCIM\\100NCZ_8\\DSC_0000.JPG",0)==-1);
     assert(live_sync_file(f,"B:\\DCIM\\101NCZ_8\\DSC_0002.NEF",1)==0&&!strcmp(f,"B:\\LIVE\\101NCZ_8\\DSC_0002.MOV"));}
    assert(live_sync_directory(dir,"A:\\DCIM\\100NCZ_8\\DSC_0001.NEF")==0);
    const char *bad[]={"A:\\DCIM\\100NCZ_8\\DSC_0000.JPG","A:\\DCIM\\099NCZ_8\\DSC_0001.JPG","A:\\DCIM\\100NCZ_8\\..C_0001.JPG","A:\\DCIM\\100NCZ_8\\DSC_0001.JPG/../CLIP.MOV","C:\\DCIM\\100NCZ_8\\DSC_0001.JPG","A:/DCIM/100NCZ_8/DSC_0001.JPG","A:\\LIVE\\100NCZ_8\\DSC_0001.JPG"};
    for(unsigned i=0;i<sizeof bad/sizeof *bad;i++)assert(live_sync_directory(dir,bad[i])==-1);
    char buf[300];snprintf(buf,sizeof buf,"%ssize=1\n",manifest);assert(live_manifest_parse(buf,strlen(buf),&m)==-1);
    snprintf(buf,sizeof buf,"native=A:\\DCIM\\100NCZ_8\\DSC_0001.JPG\nsize=18446744073709551616\nuuid=19FEF38C-CA15-4047-D02B-A6A72CC4A198\nvolume_generation=1\n");assert(live_manifest_parse(buf,strlen(buf),&m)==-1);
    memcpy(buf,manifest,sizeof manifest);buf[9]=0;assert(live_manifest_parse(buf,sizeof manifest-1,&m)==-1);
    assert(live_manifest_parse(manifest,sizeof manifest-2,&m)==0&&m.layout_100live==0u); /* final LF optional */
    assert(live_manifest_parse(manifest,20,&m)==-1);

    /* 5-line 100LIVE_ manifest -> layout_100live == 1 */
    LiveManifest m100;
    assert(live_manifest_parse(manifest_100live,sizeof manifest_100live-1,&m100)==0);
    assert(m100.layout_100live==1u&&m100.native_size==1169905&&m100.volume_generation==1);
    static const char *const want_100live[]={"A:\\DCIM\\100LIVE_\\DSC_0001.JPG","A:\\DCIM\\100LIVE_\\DSC_0001.MOV",
        "A:\\LIVEDATA\\100NCZ_8\\DSC_0001.LVP","A:\\LIVEDATA\\100NCZ_8\\DSC_0001.MAN"};
    for(unsigned k=0;k<4;k++){
        char f[64];
        assert(live_manifest_file(f,&m100,k)==0&&!strcmp(f,want_100live[k]));
    }
    /* Final LF optional on 5-line manifest */
    assert(live_manifest_parse(manifest_100live,sizeof manifest_100live-2,&m100)==0&&m100.layout_100live==1u);
    /* B: drive + .NEF native + mov= before native= */
    static const char manifest_b_nef[]="mov=B:\\DCIM\\100LIVE_\\DSC_9491.MOV\nnative=B:\\DCIM\\108NCZ_8\\DSC_9491.NEF\nsize=48123456\nuuid=19FEF38C-CA15-4047-D02B-A6A72CC4A198\nvolume_generation=2\n";
    LiveManifest mb;
    assert(live_manifest_parse(manifest_b_nef,sizeof manifest_b_nef-1,&mb)==0&&mb.layout_100live==1u);
    {
        char f[64];
        assert(live_manifest_file(f,&mb,LIVE_FILE_JPG)==0&&!strcmp(f,"B:\\DCIM\\100LIVE_\\DSC_9491.JPG"));
        assert(live_manifest_file(f,&mb,LIVE_FILE_MOV)==0&&!strcmp(f,"B:\\DCIM\\100LIVE_\\DSC_9491.MOV"));
        assert(live_manifest_file(f,&mb,LIVE_FILE_LVP)==0&&!strcmp(f,"B:\\LIVEDATA\\108NCZ_8\\DSC_9491.LVP"));
        assert(live_manifest_file(f,&mb,LIVE_FILE_MAN)==0&&!strcmp(f,"B:\\LIVEDATA\\108NCZ_8\\DSC_9491.MAN"));
    }
    /* Reject malformed / mismatched / duplicate mov= lines */
    static const char *const bad_mov[]={
        "mov=A:\\DCIM\\100LIVE_\\DSC_0002.MOV\n",     /* wrong stem */
        "mov=A:\\DCIM\\108NCZ_8\\DSC_0001.MOV\n",     /* wrong folder (108NCZ_8) */
        "mov=A:\\DCIM\\100NCZ_8\\DSC_0001.MOV\n",     /* wrong folder (100NCZ_8) */
        "mov=A:\\LIVE\\100LIVE_\\DSC_0001.MOV\n",     /* wrong root */
        "mov=B:\\DCIM\\100LIVE_\\DSC_0001.MOV\n",     /* wrong drive */
        "mov=A:\\DCIM\\100LIVE_\\DSC_0001.JPG\n",     /* wrong ext */
        "mov=A:\\DCIM\\100LIVE_\\DSC_0001.mov\n",     /* lowercase ext */
        "mov=A:\\DCIM\\100live_\\DSC_0001.MOV\n",     /* lowercase folder */
        "mov=A:/DCIM/100LIVE_/DSC_0001.MOV\n",        /* forward slashes */
        "mov=A:\\DCIM\\100LIVE_\\DSC_0001.MO\n",      /* truncated */
        "mov=A:\\DCIM\\100LIVE_\\DSC_0001.MOVX\n",    /* overlong */
        "mov=\n",                                     /* empty */
    };
    for(unsigned i=0;i<sizeof bad_mov/sizeof *bad_mov;i++){
        LiveManifest guard=m;
        snprintf(buf,sizeof buf,"%s%s",manifest,bad_mov[i]);
        assert(live_manifest_parse(buf,strlen(buf),&guard)==-1);
        assert(!memcmp(&guard,&m,sizeof m));
    }
    /* Duplicate mov= rejected */
    snprintf(buf,sizeof buf,"%smov=A:\\DCIM\\100LIVE_\\DSC_0001.MOV\n",manifest_100live);
    assert(live_manifest_parse(buf,strlen(buf),&m100)==-1);
    /* Lowercase stem in mov= rejected even if native= matches lowercase */
    static const char lower_stem[]="native=A:\\DCIM\\100NCZ_8\\dsc_0001.JPG\nsize=1169905\nuuid=19FEF38C-CA15-4047-D02B-A6A72CC4A198\nvolume_generation=1\nmov=A:\\DCIM\\100LIVE_\\dsc_0001.MOV\n";
    assert(live_manifest_parse(lower_stem,sizeof lower_stem-1,&m100)==-1);
    /* Missing mandatory field even with mov= rejected */
    static const char missing_size[]="native=A:\\DCIM\\100NCZ_8\\DSC_0001.JPG\nuuid=19FEF38C-CA15-4047-D02B-A6A72CC4A198\nvolume_generation=1\nmov=A:\\DCIM\\100LIVE_\\DSC_0001.MOV\n";
    assert(live_manifest_parse(missing_size,sizeof missing_size-1,&m100)==-1);
    /* Invalid live_manifest_file arguments rejected */
    {
        char f[64];
        LiveManifest corrupt=m100;corrupt.layout_100live=2u;
        assert(live_manifest_file(0,&m100,0)==-1);
        assert(live_manifest_file(f,0,0)==-1);
        assert(live_manifest_file(f,&corrupt,0)==-1);
        corrupt=m100;corrupt.layout_100live=1u;strcpy(corrupt.native_path,"A:\\DCIM\\100NCZ_8\\..C_0001.JPG");
        assert(live_manifest_file(f,&corrupt,LIVE_FILE_MOV)==-1);
    }
}
static void sync_test(void){
    LiveManifest m;assert(!live_manifest_parse(manifest,sizeof manifest-1,&m));LiveSyncJournal j={0};Card c=fresh();LiveSyncOps o=ops(&c);
    c.nef=1;assert(!live_sync_enqueue(&j,LIVE_SYNC_DELETE,&m));assert(!c.read_calls);assert(live_sync_step(&j,&o)==1);assert(!c.mutations&&!c.dir_removed); /* JPEG removed, RAW remains. */
    c.nef=0;assert(!live_sync_enqueue(&j,LIVE_SYNC_DELETE,&m));assert(live_sync_step(&j,&o)==1);assert(!c.dir_removed&&c.removes==4&&c.yields==4);for(unsigned i=0;i<4;i++)assert(c.remove_order[i]==i); /* MANIFEST last. */
    c=fresh();o=ops(&c);c.jpg=c.nef=1;c.protected_members=1;assert(!live_sync_enqueue(&j,LIVE_SYNC_PROTECT,&m));assert(live_sync_step(&j,&o)==1);for(unsigned i=0;i<4;i++)assert(c.readonly[i]);assert(c.jpg&&c.nef&&!c.removes);
    c.protected_members=0;assert(!live_sync_enqueue(&j,LIVE_SYNC_PROTECT,&m));assert(live_sync_step(&j,&o)==1);for(unsigned i=0;i<4;i++)assert(!c.readonly[i]);
    for(unsigned reason=0;reason<5;reason++){
        c=fresh();o=ops(&c);c.unreadable=reason==0;c.epoch=reason==1?2:1;c.manifest_bad=reason==2;c.group_error=reason==3;LiveManifest id=m;if(reason==4)id.native_size++;
        assert(!live_sync_enqueue(&j,LIVE_SYNC_GC,&id));assert(live_sync_step(&j,&o)==2);assert(j.count==1&&!c.mutations);j=(LiveSyncJournal){0};
    }
    c=fresh();o=ops(&c);c.change_after=2;assert(!live_sync_enqueue(&j,LIVE_SYNC_DELETE,&m));assert(live_sync_step(&j,&o)==2);assert(c.removes==1&&!c.dir_removed&&j.count==1);c.change_after=0;assert(live_sync_step(&j,&o)==1&&c.removes==4&&!c.exists[3]&&!j.count); /* idempotent retry */
    c=fresh();o=ops(&c);c.fail_file=1;assert(!live_sync_enqueue(&j,LIVE_SYNC_DELETE,&m));assert(live_sync_step(&j,&o)==2);assert(c.exists[3]&&j.count==1);c.fail_file=-1;assert(live_sync_step(&j,&o)==1);for(unsigned i=0;i<4;i++)assert(!c.exists[i]);
    for(unsigned i=0;i<LIVE_SYNC_CAPACITY;i++)assert(!live_sync_enqueue(&j,LIVE_SYNC_GC,&m));assert(live_sync_enqueue(&j,LIVE_SYNC_GC,&m)==-1&&j.overflow==1);
    LiveManifest unsafe=m;strcpy(unsafe.native_path,"A:\\DCIM\\100NCZ_8\\..C_0001.JPG");j=(LiveSyncJournal){0};assert(live_sync_enqueue(&j,LIVE_SYNC_DELETE,&unsafe)==-1&&j.count==0);
    assert(live_sync_step(&j,&o)==0);

    /* 100LIVE_ layout: delete cleans A:\DCIM\100LIVE_\DSC_0001.{JPG,MOV} + A:\LIVEDATA\100NCZ_8\DSC_0001.{LVP,MAN} */
    LiveManifest m100;assert(!live_manifest_parse(manifest_100live,sizeof manifest_100live-1,&m100));
    c=fresh();c.layout_100live=1;o=ops(&c);
    c.nef=1;assert(!live_sync_enqueue(&j,LIVE_SYNC_DELETE,&m100));assert(live_sync_step(&j,&o)==1&&!c.mutations);
    c.nef=0;assert(!live_sync_enqueue(&j,LIVE_SYNC_DELETE,&m100));assert(live_sync_step(&j,&o)==1);
    assert(!c.dir_removed&&c.removes==4&&c.yields==4);
    for(unsigned i=0;i<4;i++)assert(!c.exists[i]&&c.remove_order[i]==i);
    /* 100LIVE_ layout: protect/unprotect toggles readonly on all 4 paths */
    c=fresh();c.layout_100live=1;c.jpg=1;c.protected_members=1;o=ops(&c);
    assert(!live_sync_enqueue(&j,LIVE_SYNC_PROTECT,&m100));assert(live_sync_step(&j,&o)==1);
    for(unsigned i=0;i<4;i++)assert(c.readonly[i]&&c.exists[i]);
    c.protected_members=0;assert(!live_sync_enqueue(&j,LIVE_SYNC_PROTECT,&m100));assert(live_sync_step(&j,&o)==1);
    for(unsigned i=0;i<4;i++)assert(!c.readonly[i]&&c.exists[i]);
    /* Layout mismatch between enqueued legacy identity and 100LIVE_ on-disk manifest defers safely */
    c=fresh();c.layout_100live=1;o=ops(&c);
    assert(!live_sync_enqueue(&j,LIVE_SYNC_DELETE,&m));assert(live_sync_step(&j,&o)==2&&j.count==1&&!c.mutations);
}
int main(void){manifest_test();sync_test();puts("preview_sync: PASS (legacy + 100LIVE_ manifest/mov=, live_manifest_file, RAW+JPEG, protect, media/error guards, path confinement, retries, queue)");return 0;}
