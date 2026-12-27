/* Read-only SQLite cursor adapter. Inspired by Kensac's submission #264.
** These cursors are valid only within the owning connection's read snapshot. */
typedef struct TdRow {
  i64 id, likes;
  u32 end[3];
} TdRow;

typedef struct TdCell {
  const u8 *ptr;
  u32 type, len;
} TdCell;

/* Only decode inline, short records. Any unfamiliar shape (including an
** overflow page) asks the caller to rerun the request using ordinary SQL. */
static int td_fields(BtCursor *cur, int n, TdCell *fields){
  u32 size, limit, h, pos, i;
  /* PayloadSize parses and validates the current cell header first.
  ** PayloadFetch requires that header and returns a borrowed pointer. */
  u32 total = sqlite3BtreePayloadSize(cur);
  const u8 *p = sqlite3BtreePayloadFetch(cur, &size);
  if(!p || !size || size!=total) return 0;
  limit = p[0];
  if(limit<2 || limit>=128 || limit>size) return 0;
  pos = limit;
  h = 1;
  for(i=0; i<(u32)n; i++){
    u32 serial = 0, len;
    int j;
    for(j=0; j<3; j++){
      if(h>=limit) return 0;
      serial = (serial<<7) | (p[h]&127);
      if(!(p[h++]&128)) break;
    }
    if(j==3 || serial==10 || serial==11) return 0;
    len = sqlite3VdbeSerialTypeLen(serial);
    if(len>size-pos) return 0;
    fields[i] = (TdCell){p+pos, serial, len};
    pos += len;
  }
  return 1;
}

static int td_int(TdCell f, i64 *v){
  Mem m;
  if(f.type<1 || f.type==7 || f.type>9) return 0;
  sqlite3VdbeSerialGet(f.ptr, f.type, &m);
  *v = m.u.i;
  return 1;
}

static int td_text(TdCell f, u8 *text, u32 capacity, u32 *used, u32 *end){
  if(f.type<13 || !(f.type&1) || f.len>capacity-*used) return 0;
  memcpy(text+*used, f.ptr, f.len);
  *used += f.len;
  *end = *used;
  return 1;
}

/* Read an integer prefix through SQLite's payload API. Both columns of
** the ordinary likes index record have single-byte serial types. */
static inline int td_like_id(BtCursor *cur, i64 *value){
  u32 n,total=sqlite3BtreePayloadSize(cur);
  const u8 *p=sqlite3BtreePayloadFetch(cur,&n);
  if(p && n==total && n>=5 && p[0]==3 && p[1]>=2 && p[1]<=4 &&
      n>=3u+p[1] && p[2]<128 && !(p[3]&128)){
    u32 x=((u32)p[3]<<8)|p[4];
    if(p[1]>2) x=(x<<8)|p[5];
    if(p[1]>3) x=(x<<8)|p[6];
    *value=x;
    return 1;
  }
  TdCell f;
  return td_fields(cur,1,&f) && td_int(f,value);
}

/* Seek the lower bound of the post_id prefix in likes_post_id_idx, then
** walk precisely that range. Index keys also include the unique rowid. */
static int td_count(BtCursor *c, KeyInfo *info, i64 id, i64 *count){
  Mem value = {0};
  UnpackedRecord key = {0};
  int cmp, rc;
  value.flags = MEM_Int;
  value.u.i = id;
  key.pKeyInfo = info;
  key.aMem = &value;
  key.nField = 1;
  key.default_rc = 1;
  rc = sqlite3BtreeIndexMoveto(c,&key,&cmp);
  if(rc!=SQLITE_OK || key.errCode) return 0;
  if(cmp<0) rc = sqlite3BtreeNext(c,0);
  while(rc==SQLITE_OK){
    i64 post;
    if(!td_like_id(c,&post)) return 0;
    if(post!=id) break;
    (*count)++;
    rc = sqlite3BtreeNext(c,0);
  }
  return rc==SQLITE_OK || rc==SQLITE_DONE;
}

/* Cursors never outlive a read pass. A users cursor per feed position
** lets SQLite handle an exact repeat as an already-positioned seek.
** Always seek by the actual uid and decode the live record again. */
typedef struct TdScan {
  sqlite3 *db;
  BtCursor posts, users, likes, order, likeRange;
  KeyInfo *likeKey, *orderKey;
  BtCursor *authors;
  int opened;
  /* A proof about ordering, valid only within this pinned read transaction.
  ** No post IDs, column values or payload pointers are retained here. */
  int consecutive;
  int rangeOpen;
} TdScan;

typedef struct TdGroup {
  TdScan scan;
  BtCursor authors[20];
} TdGroup;

static void td_finish(TdScan *s){
  while(s->opened) sqlite3BtreeCloseCursor(&s->authors[--s->opened]);
  if(s->rangeOpen) sqlite3BtreeCloseCursor(&s->likeRange);
  sqlite3BtreeCloseCursor(&s->order);
  sqlite3BtreeCloseCursor(&s->likes);
  sqlite3BtreeCloseCursor(&s->users);
  sqlite3BtreeCloseCursor(&s->posts);
  sqlite3KeyInfoUnref(s->orderKey);
  sqlite3KeyInfoUnref(s->likeKey);
}

static int td_init(sqlite3 *db, Btree *bt, TdScan *s, int feed){
  Table *p, *u;
  Index *l, *o;
  s->db = db;
  s->authors = 0;
  s->opened = 0;
  s->consecutive = 0;
  s->rangeOpen = 0;
  sqlite3BtreeCursorZero(&s->posts);
  sqlite3BtreeCursorZero(&s->users);
  sqlite3BtreeCursorZero(&s->likes);
  sqlite3BtreeCursorZero(&s->order);
  s->orderKey = s->likeKey = 0;
  if(sqlite3BtreeTxnState(bt)!=SQLITE_TXN_READ || ENC(db)!=SQLITE_UTF8) return 0;
#ifndef SQLITE_OMIT_SHARED_CACHE
  if(bt->sharable) return 0;
#endif
  p = sqlite3FindTable(db,"posts","main");
  u = sqlite3FindTable(db,"users","main");
  l = sqlite3FindIndex(db,"likes_post_id_idx","main");
  o = sqlite3FindIndex(db,"posts_created_at_id_idx","main");
  if(!p || !u || !l || !o || p->nCol!=4 || u->nCol!=3 || l->nColumn!=2
     || o->nColumn!=3 || l->aiColumn[0]!=1 || l->aSortOrder[0]
     || o->aiColumn[0]!=3 || o->aiColumn[1]!=0
     || !o->aSortOrder[0] || !o->aSortOrder[1]) return 0;
  s->likeKey = sqlite3KeyInfoAlloc(db,2,0);
  if(!s->likeKey || sqlite3BtreeCursor(bt,p->tnum,0,0,&s->posts)
     || sqlite3BtreeCursor(bt,u->tnum,0,0,&s->users)
     || sqlite3BtreeCursor(bt,l->tnum,0,s->likeKey,&s->likes)) return 0;
  if(feed){
    s->orderKey = sqlite3KeyInfoAlloc(db,3,0);
    if(!s->orderKey) return 0;
    s->orderKey->aSortFlags[0] = s->orderKey->aSortFlags[1] = KEYINFO_ORDER_DESC;
    if(sqlite3BtreeCursor(bt,o->tnum,0,s->orderKey,&s->order)) return 0;
  }
  return 1;
}

/* Produce directly into the caller's uninitialized spare capacity. Return
** -2 on a cold string or capacity miss, discarding the entire partial
** body. Rust retries the normal Unicode/escaping reader in this snapshot.
** No pointer into a SQLite record survives any cursor movement. */
#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif
typedef struct TdOut {
  u8 *p;
  u32 remaining;
} TdOut;

static inline int td_put(TdOut *out, const char *src, u32 n){
  if(n>out->remaining) return 0;
  memcpy(out->p,src,n);
  out->p+=n;
  out->remaining-=n;
  return 1;
}
#define TD_PUT(out,lit) td_put((out),(lit),sizeof(lit)-1)

static const char td_pairs[]=
  "0001020304050607080910111213141516171819"
  "2021222324252627282930313233343536373839"
  "4041424344454647484950515253545556575859"
  "6061626364656667686970717273747576777879"
  "8081828384858687888990919293949596979899";

static inline int td_decimal(TdOut *out, i64 value){
  if((u64)value<=9){
    if(!out->remaining) return 0;
    *out->p++=(u8)('0'+value);
    out->remaining--;
    return 1;
  }
  const char *pairs=td_pairs;
  /* Emit common positive rowids straight into the result. Narrow arithmetic
  ** and fixed-size copies avoid reversing and copying a temporary buffer. */
  if((u64)value>=10000 && (u64)value<=99999999){
    u32 v=(u32)value;
    u32 hi=v/10000, lo=v%10000;
    u32 n=hi>=1000 ? 8 : hi>=100 ? 7 : hi>=10 ? 6 : 5;
    if(n>out->remaining) return 0;
    u8 *end=out->p+n;
    memcpy(end-2,pairs+2*(lo%100),2);
    memcpy(end-4,pairs+2*(lo/100),2);
    if(n==5) end[-5]=(u8)('0'+hi);
    else {
      memcpy(end-6,pairs+2*(hi%100),2);
      if(n==7) end[-7]=(u8)('0'+hi/100);
      if(n==8) memcpy(end-8,pairs+2*(hi/100),2);
    }
    out->p=end;
    out->remaining-=n;
    return 1;
  }
  char buf[20];
  int pos=sizeof(buf);
  u64 v=value<0 ? (u64)0-(u64)value : (u64)value;
  while(v>=100){
    pos-=2;
    memcpy(buf+pos,pairs+2*(v%100),2);
    v/=100;
  }
  if(v<10) buf[--pos]=(char)('0'+v);
  else {
    pos-=2;
    memcpy(buf+pos,pairs+2*v,2);
  }
  if(value<0) buf[--pos]='-';
  return td_put(out,buf+pos,sizeof(buf)-pos);
}

#if defined(__SSE2__)
static inline __m128i td_special(__m128i x){
  return _mm_or_si128(_mm_cmplt_epi8(x,_mm_set1_epi8(32)),
      _mm_or_si128(_mm_cmpeq_epi8(x,_mm_set1_epi8('"')),
                   _mm_cmpeq_epi8(x,_mm_set1_epi8('\\'))));
}
#elif defined(__aarch64__)
static inline uint8x16_t td_special(uint8x16_t x){
  return vorrq_u8(vcltq_s8(vreinterpretq_s8_u8(x),vdupq_n_s8(32)),
      vorrq_u8(vceqq_u8(x,vdupq_n_u8('"')),vceqq_u8(x,vdupq_n_u8('\\'))));
}
#endif

#if defined(__SSE2__) || defined(__aarch64__)
/* All calls refer to 16 bytes inside the current field. The caller has
** reserved all destination bytes. Accumulate invalid-byte masks and
** reduce once before publishing the post prefix. */
#if defined(__SSE2__)
typedef __m128i TdMask;
static inline TdMask td_copy16(u8 *dst, const u8 *src){
  TdMask v=_mm_loadu_si128((const __m128i*)src);
  _mm_storeu_si128((__m128i*)dst,v);
  return td_special(v);
}
static inline TdMask td_or(TdMask a,TdMask b){return _mm_or_si128(a,b);}
static inline int td_bad(TdMask a){return _mm_movemask_epi8(a);}
#else
typedef uint8x16_t TdMask;
static inline TdMask td_copy16(u8 *dst, const u8 *src){
  TdMask v=vld1q_u8(src);
  vst1q_u8(dst,v);
  return td_special(v);
}
static inline TdMask td_or(TdMask a,TdMask b){return vorrq_u8(a,b);}
static inline int td_bad(TdMask a){return vmaxvq_u8(a);}
#endif

/* Copy a complete field, overlapping the final vector if necessary.
** This never reads or writes past the field, including on an error. */
static inline TdMask td_copy_text(u8 *dst,const u8 *src,u32 len){
  TdMask a=td_copy16(dst,src);
  u32 i=16;
  for(;i+32<len;i+=32){
    TdMask x=td_copy16(dst+i,src+i);
    TdMask y=td_copy16(dst+i+16,src+i+16);
    a=td_or(a,td_or(x,y));
  }
  if(i+16<len) a=td_or(a,td_copy16(dst+i,src+i));
  return td_or(a,td_copy16(dst+len-16,src+len-16));
}
#endif

static inline int td_ascii(TdOut *out, TdCell f){
  if(f.type<13 || !(f.type&1) || f.len>out->remaining) return 0;
  u32 i=0;
#if defined(__SSE2__) || defined(__aarch64__)
  /* Validate both ends together for short fields. The overlap always
  ** copies the same bytes. Neither vector crosses the field boundary. */
  if(f.len>=8 && f.len<=32){
    if(f.len<16){
      u32 last=f.len-8;
#if defined(__SSE2__)
      __m128i a=_mm_loadl_epi64((const __m128i *)f.ptr);
      __m128i b=_mm_loadl_epi64((const __m128i *)(f.ptr+last));
      if(_mm_movemask_epi8(td_special(_mm_unpacklo_epi64(a,b)))) return 0;
      _mm_storel_epi64((__m128i *)out->p,a);
      _mm_storel_epi64((__m128i *)(out->p+last),b);
#else
      uint8x8_t a=vld1_u8(f.ptr), b=vld1_u8(f.ptr+last);
      if(vmaxvq_u8(td_special(vcombine_u8(a,b)))) return 0;
      vst1_u8(out->p,a);
      vst1_u8(out->p+last,b);
#endif
    }else{
      u32 last=f.len-16;
#if defined(__SSE2__)
      __m128i a=_mm_loadu_si128((const __m128i *)f.ptr);
      __m128i b=_mm_loadu_si128((const __m128i *)(f.ptr+last));
      if(_mm_movemask_epi8(_mm_or_si128(td_special(a),td_special(b)))) return 0;
      _mm_storeu_si128((__m128i *)out->p,a);
      _mm_storeu_si128((__m128i *)(out->p+last),b);
#else
      uint8x16_t a=vld1q_u8(f.ptr), b=vld1q_u8(f.ptr+last);
      if(vmaxvq_u8(vorrq_u8(td_special(a),td_special(b)))) return 0;
      vst1q_u8(out->p,a);
      vst1q_u8(out->p+last,b);
#endif
    }
    out->remaining-=f.len;
    out->p+=f.len;
    return 1;
  }
  if(f.len>32){
    if(td_bad(td_copy_text(out->p,f.ptr,f.len))) return 0;
    i=f.len;
  }
#endif
  for(;i<f.len;i++){
    u8 c=f.ptr[i];
    if(c<32 || c>127 || c=='"' || c=='\\') return 0;
    out->p[i]=c;
  }
  out->remaining-=f.len;
  out->p+=f.len;
  return 1;
}

static inline int td_post_json(TdOut *out,int comma,i64 id,TdCell body,TdCell date){
#if defined(__SSE2__) || defined(__aarch64__)
  /* The two strings belong to the same pinned SQLite payload. Finish
  ** both before calling any other B-tree routine. On an escaping miss
  ** the caller discards the entire response and retries through Rust. */
  if((u64)id>=100000 && (u64)id<1000000 && body.len>=16 && body.len<=500
      && body.type==13+2*body.len && date.len==24 && date.type==61){
    static const char start[]=",{\"id\":";
    static const char middle[]=",\"body\":\"";
    static const char created[]="\",\"created_at\":\"";
    u32 head=sizeof(start)-2+!!comma;
    u32 size=head+6+sizeof(middle)-1+body.len+sizeof(created)-1+24;
    if(size>out->remaining) return 0;
    u8 *p=out->p;
    memcpy(p,start+!comma,head);
    p+=head;
    u32 v=(u32)id;
    memcpy(p,td_pairs+2*(v/10000),2);
    memcpy(p+2,td_pairs+2*((v/100)%100),2);
    memcpy(p+4,td_pairs+2*(v%100),2);
    memcpy(p+6,middle,sizeof(middle)-1);
    p+=6+sizeof(middle)-1;
    TdMask invalid=td_copy_text(p,body.ptr,body.len);
    p+=body.len;
    memcpy(p,created,sizeof(created)-1);
    p+=sizeof(created)-1;
    TdMask stamp=td_copy_text(p,date.ptr,24);
    if(td_bad(td_or(invalid,stamp))) return 0;
    out->p=p+24;
    out->remaining-=size;
    return 1;
  }
#endif
  return (!comma || TD_PUT(out,",")) && TD_PUT(out,"{\"id\":") && td_decimal(out,id)
         && TD_PUT(out,",\"body\":\"") && td_ascii(out,body)
         && TD_PUT(out,"\",\"created_at\":\"") && td_ascii(out,date);
}

/* Short SQLite records with the schema's usual integer and text widths.
** SQLite owns lookup, movement and payload access. Unrecognized layouts
** use the general checked record reader, including overflow rejection. */
static inline int td_post_fields(BtCursor *cur,TdCell *fields,i64 *uid){
  u32 n,total=sqlite3BtreePayloadSize(cur);
  const u8 *p=sqlite3BtreePayloadFetch(cur,&n);
  if(p && n==total && n>=30 && (p[0]==5 || p[0]==6) && p[1]==0
      && p[2]>=1 && p[2]<=4 && p[p[0]-1]==61){
    u32 h=p[0], w=p[2], type=p[3];
    if(h==6){
      if(!(type&128) || p[4]>=128) goto general;
      type=((type&127)<<7)|p[4];
    }else if(type>=128) goto general;
    if(type>=13 && (type&1) && n==h+w+((type-13)>>1)+24){
      u32 v=p[h];
      for(u32 j=1;j<w;j++) v=(v<<8)|p[h+j];
      if(!(p[h]&128)){
        *uid=v;
        fields[2]=(TdCell){p+h+w,type,n-h-w-24};
        fields[3]=(TdCell){p+n-24,61,24};
        return 1;
      }
    }
  }
general:
  return td_fields(cur,4,fields) && td_int(fields[1],uid);
}

static inline int td_author_field(BtCursor *cur,TdCell *f){
  u32 n,total=sqlite3BtreePayloadSize(cur);
  const u8 *p=sqlite3BtreePayloadFetch(cur,&n);
  if(p && n==total && n>=4 && p[0]==4 && !p[1] && p[2]>=13 && p[2]<128
      && (p[2]&1) && p[3]==61 && n==28u+((p[2]-13u)>>1)){
    f[1]=(TdCell){p+4,p[2],n-28};
    return 1;
  }
  return td_fields(cur,2,f);
}

/* A previous chronological walk proved the 20 table positions within
** this snapshot. This request re-read both end keys. If all 20 IDs are
** above the largest liked ID, no per-row index range can match. Keep
** this loop separate so no generic cursor setup, count formatting or
** row-array branches remain in the common case. Re-read all fields. */
static int td_unliked_tail(TdScan *s, i64 newest, TdOut *out){
  for(int i=0;i<20;i++){
    i64 uid, id=newest;
    TdCell f[4];
    if(i){
      if(sqlite3BtreePrevious(&s->posts,0)!=SQLITE_OK) return -1;
      id=sqlite3BtreeIntegerKey(&s->posts);
      if(id!=newest-i) return -1;
    }
    if(!td_post_fields(&s->posts,f,&uid)) return -1;
    if(!td_post_json(out,i,id,f[2],f[3])) return -2;
    BtCursor *author=&s->authors[i];
    int cmp;
    if(sqlite3BtreeTableMoveto(author,uid,0,&cmp) || cmp || !td_author_field(author,f)) return -1;
    if(!TD_PUT(out,"\",\"author\":\"") || !td_ascii(out,f[1])
       || !TD_PUT(out,"\",\"like_count\":0}")) return -2;
  }
  return 20;
}

static inline int td_rows(TdScan *s, int feed, i64 id, TdRow *rows, u8 *text, u32 capacity,
                          int walk, TdOut *out){
  i64 last = 0;
  i64 previous = 0;
  int i, empty, noLikes, cmp;
  u32 used = 0;
  int tail = feed && walk && s->consecutive==1;
  int prove = feed && walk && !s->consecutive;
  i64 newest = 0;
  if(sqlite3BtreeLast(&s->likes,&noLikes)) return -1;
  if(!noLikes && !td_like_id(&s->likes,&last)) return -1;
  if(tail || prove){
    if(sqlite3BtreeLast(&s->posts,&empty)) return -1;
    if(empty) return 0;
    newest = sqlite3BtreeIntegerKey(&s->posts);
    if(tail && out && s->opened==20 && newest>=20 && (noLikes || last<newest-19))
      return td_unliked_tail(s,newest,out);
    if(prove) s->consecutive = -1;
    if(newest<20) prove=0;
  }
  if(feed && !tail){
    if(sqlite3BtreeFirst(&s->order,&empty)) return -1;
    if(empty) return 0;
  }
  for(i=0; i<(feed ? 20 : 1); i++){
    TdCell f[4];
    i64 uid, likes=0;
    BtCursor *author=&s->users;
    int located = 0;
    if(tail){
      /* Every row is fetched again through SQLite. The earlier index scan
      ** proved the table suffix is exactly the first 20 in this snapshot. */
      if(i && sqlite3BtreePrevious(&s->posts,0)!=SQLITE_OK) return -1;
      id=sqlite3BtreeIntegerKey(&s->posts);
      located=1;
    }else if(feed){
      if(i){
        int next = sqlite3BtreeNext(&s->order,0);
        if(next==SQLITE_DONE) break;
        if(next!=SQLITE_OK) return -1;
      }
      if(!td_fields(&s->order,2,f) || !td_int(f[1],&id)) return -1;
      if(prove && id!=newest-i) prove=0;
      /* Adjacent in time often means adjacent on disk. Check the real
      ** rowid on each step. An inversion or gap only costs a normal seek. */
      if(walk && i && id<previous){
        int rc = sqlite3BtreePrevious(&s->posts,0);
        if(rc==SQLITE_OK) located = sqlite3BtreeIntegerKey(&s->posts)==id;
        else if(rc!=SQLITE_DONE) return -1;
      }
    }
    if(!located){
      if(sqlite3BtreeTableMoveto(&s->posts,id,0,&cmp)) return -1;
      if(cmp) return feed ? -1 : 0;
    }
    previous=id;
    if(!td_post_fields(&s->posts,f,&uid)) return -1;
    if(out){
      if(!td_post_json(out,i,id,f[2],f[3])) return -2;
    }else if(!td_text(f[2],text,capacity,&used,&rows[i].end[0])
          || !td_text(f[3],text,capacity,&used,&rows[i].end[1])) return -1;
    if(feed && s->authors){
      author=&s->authors[i];
      if(i==s->opened){
        sqlite3BtreeCursorZero(author);
        if(sqlite3BtreeCursor(s->users.pBtree,s->users.pgnoRoot,0,0,author)) return -1;
        s->opened++;
      }
    }
    if(sqlite3BtreeTableMoveto(author,uid,0,&cmp) || cmp || !td_author_field(author,f)) return -1;
    if(out){
      if(!TD_PUT(out,"\",\"author\":\"") || !td_ascii(out,f[1])) return -2;
    }else if(!td_text(f[1],text,capacity,&used,&rows[i].end[2])) return -1;
    if(!noLikes && id<=last){
      /* Keep the end cursor parked in a grouped snapshot. SQLite can
      ** satisfy Last without descending the tree again. Never retain a
      ** maximum ID or a count between requests. */
      BtCursor *range=&s->likes;
      if(s->authors){
        range=&s->likeRange;
        if(!s->rangeOpen){
          sqlite3BtreeCursorZero(range);
          if(sqlite3BtreeCursor(s->likes.pBtree,s->likes.pgnoRoot,0,s->likeKey,range)) return -1;
          s->rangeOpen=1;
        }
      }
      if(!td_count(range,s->likeKey,id,&likes)) return -1;
    }
    if(out){
      if(!TD_PUT(out,"\",\"like_count\":") || !td_decimal(out,likes)
         || !TD_PUT(out,"}")) return -2;
    }else{
      rows[i].id=id;
      rows[i].likes=likes;
    }
  }
  if(prove && i==20) s->consecutive=1;
  return i;
}

int td_fetch(sqlite3 *db, int feed, i64 id, TdRow *rows, u8 *text, u32 capacity){
  Btree *bt = db->aDb[0].pBt;
  TdScan scan;
  int n = -1;
  sqlite3_mutex_enter(db->mutex);
  sqlite3BtreeEnter(bt);
  if(td_init(db,bt,&scan,feed)) n = td_rows(&scan,feed,id,rows,text,capacity,0,0);
  td_finish(&scan);
  sqlite3BtreeLeave(bt);
  sqlite3_mutex_leave(db->mutex);
  return n;
}

/* This mode requires an explicit transaction, a private, single-owner
** handle and an established read snapshot. Close before COMMIT or write. */
TdScan *td_batch_open(sqlite3 *db){
  Btree *bt = db->aDb[0].pBt;
  TdScan *s;
  if(sqlite3_get_autocommit(db)) return 0;
  TdGroup *group = sqlite3_malloc(sizeof(*group));
  if(!group) return 0;
  s = &group->scan;
  sqlite3_mutex_enter(db->mutex);
  sqlite3BtreeEnter(bt);
  if(!td_init(db,bt,s,1)){
    td_finish(s);
    sqlite3_free(s);
    s = 0;
  }else s->authors=group->authors;
  sqlite3BtreeLeave(bt);
  sqlite3_mutex_leave(db->mutex);
  return s;
}

int td_batch_read(TdScan *s, int feed, i64 id, TdRow *rows, u8 *text, u32 capacity){
  sqlite3 *db = s->db;
  Btree *bt = db->aDb[0].pBt;
  int n = -1;
  sqlite3_mutex_enter(db->mutex);
  sqlite3BtreeEnter(bt);
  if(!db->autoCommit && sqlite3BtreeTxnState(bt)==SQLITE_TXN_READ)
    n = td_rows(s,feed,id,rows,text,capacity,1,0);
  sqlite3BtreeLeave(bt);
  sqlite3_mutex_leave(db->mutex);
  return n;
}

/* A positive result is the exact initialized byte count. Zero is a
** missing point lookup. A negative result never publishes any bytes. */
int td_batch_json(TdScan *s, int feed, i64 id, u8 *dst, u32 capacity){
  sqlite3 *db=s->db;
  Btree *bt=db->aDb[0].pBt;
  TdOut out={dst,capacity};
  int n=-1;
  if(capacity>65536) return -2;
  if(!(feed ? TD_PUT(&out,"{\"posts\":[") : TD_PUT(&out,"{\"post\":"))) return -2;
  sqlite3_mutex_enter(db->mutex);
  sqlite3BtreeEnter(bt);
  if(!db->autoCommit && sqlite3BtreeTxnState(bt)==SQLITE_TXN_READ)
    n=td_rows(s,feed,id,0,0,0,1,&out);
  sqlite3BtreeLeave(bt);
  sqlite3_mutex_leave(db->mutex);
  if(n<0 || (!feed && !n)) return n;
  if(!(feed ? TD_PUT(&out,"]}") : TD_PUT(&out,"}"))) return -2;
  return (int)(capacity-out.remaining);
}
#undef TD_PUT

void td_batch_close(TdScan *s){
  sqlite3 *db = s->db;
  Btree *bt = db->aDb[0].pBt;
  sqlite3_mutex_enter(db->mutex);
  sqlite3BtreeEnter(bt);
  td_finish(s);
  sqlite3BtreeLeave(bt);
  sqlite3_mutex_leave(db->mutex);
  sqlite3_free(s);
}
