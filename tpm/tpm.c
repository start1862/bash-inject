/* ============================================================================
 * tpm -- Termux Plugin Manager
 *
 * 管理 binject 版 bash 的 trans 插件（trans-plugins 目录）
 *
 * 用法:
 *   tpm install <url> [name]      从 URL / 本地路径安装插件
 *   tpm install [name]            从索引 tpm.txt / 已注册源安装
 *   tpm list                      列出已安装插件
 *   tpm enable  <name>            启用（去掉 .disabled 后缀）
 *   tpm disable <name>            禁用（加上 .disabled 后缀）
 *   tpm remove  <name>            卸载
 *   tpm upgrade                   把已安装插件全部升级到源上的最新版本
 *   tpm source add <name> <url>   注册一个远端索引源
 *   tpm source remove <name>      移除索引源
 *   tpm source list               列出索引源
 *
 * 设计要点:
 *   - 插件合法性以「加载器真实判据」为准: ELF 魔数 + 文件内存在
 *     trans_plugin_dispatch 符号名。校验不过一律拒绝安装。
 *   - 下载走 fork+exec 调 curl，不拼 shell 字符串，避免 URL 注入。
 *   - 名称做严格白名单过滤（字母数字 _ - . +），杜绝路径穿越。
 *   - 所有落盘走「临时文件 + rename」，失败不会留下半个插件。
 * ==========================================================================*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>

#define PLUGIN_DIR "/data/data/com.termux/files/usr/lib/bash/trans-plugins"
#define BASH_LIB   "/data/data/com.termux/files/usr/lib/bash"
#define INDEX_FILE BASH_LIB "/tpm.txt"
#define TPM_D      BASH_LIB "/tpm.d"
#define DB_FILE    TPM_D "/installed.txt"
#define SRC_FILE   TPM_D "/sources.txt"
#define CACHE_DIR  TPM_D "/cache"

#define SYM_DISPATCH "trans_plugin_dispatch"

/* ---------------------------------------------------------------- 小工具 */

/* mkdir -p */
static void mkpath(const char *p)
{
  char buf[1024];
  size_t i, n = strlen(p);
  if (n == 0 || n >= sizeof(buf)) return;
  memcpy(buf, p, n + 1);
  for (i = 1; i < n; i++) {
    if (buf[i] == '/') {
      buf[i] = 0;
      mkdir(buf, 0755);
      buf[i] = '/';
    }
  }
  mkdir(buf, 0755);
}

static void ensure_dirs(void)
{
  mkpath(BASH_LIB);
  mkpath(PLUGIN_DIR);
  mkpath(TPM_D);
  mkpath(CACHE_DIR);
}

static void tmppath(char *out, size_t sz, const char *tag)
{
  const char *d = getenv("TMPDIR");
  if (!d || !d[0]) d = "/data/data/com.termux/files/usr/tmp";
  mkdir(d, 0755);
  snprintf(out, sz, "%s/tpm_%s_%ld.tmp", d, tag, (long) getpid());
}

/* 名称白名单：只允许 [A-Za-z0-9_.+-]，且不能是 . 或 .. */
static int valid_name(const char *n)
{
  const char *p = n;
  if (!n || !n[0]) return 0;
  if (strcmp(n, ".") == 0 || strcmp(n, "..") == 0) return 0;
  while (*p) {
    char c = *p;
    int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
             (c >= '0' && c <= '9') || c == '_' || c == '-' ||
             c == '.' || c == '+';
    if (!ok) return 0;
    p++;
  }
  return 1;
}

/* 把用户输入的名字归一化：剥掉 .disabled 和 .so，只留裸名 */
static void norm_name(const char *in, char *out, size_t outsz)
{
  size_t n;
  if (!in) { if (outsz) out[0] = 0; return; }
  n = strlen(in);
  /* 注意用 strncmp：剥掉 .disabled 后原串尾部还留着字符，
     strcmp 会一直比到原串末尾导致误判 */
  if (n >= 9 && strncmp(in + n - 9, ".disabled", 9) == 0) n -= 9;
  if (n >= 3 && strncmp(in + n - 3, ".so", 3) == 0) n -= 3;
  if (n >= outsz) n = outsz - 1;
  memcpy(out, in, n);
  out[n] = 0;
}

/* 状态: 1=启用 0=禁用 -1=不存在 */
static int plugin_state(const char *name)
{
  char p[1100];
  snprintf(p, sizeof(p), "%s/%s.so", PLUGIN_DIR, name);
  if (access(p, F_OK) == 0) return 1;
  snprintf(p, sizeof(p), "%s/%s.so.disabled", PLUGIN_DIR, name);
  if (access(p, F_OK) == 0) return 0;
  return -1;
}

/* ================================================================ 下载 */

static int copy_file(const char *src, const char *dst)
{
  FILE *in = fopen(src, "rb");
  FILE *out;
  char buf[8192];
  size_t r;
  if (!in) return -1;
  out = fopen(dst, "wb");
  if (!out) { fclose(in); return -1; }
  while ((r = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, r, out) != r) { fclose(in); fclose(out); return -1; }
  }
  fclose(in);
  fclose(out);
  return 0;
}

static int do_download(const char *url, const char *dst)
{
  pid_t pid;
  int st;

  /* 本地路径 / file:// 直接拷贝，方便离线测试 */
  if (url[0] == '/' || strncmp(url, "file://", 7) == 0) {
    const char *src = (url[0] == '/') ? url : url + 7;
    return copy_file(src, dst);
  }

  pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    execlp("curl", "curl", "-fsSL",
           "--connect-timeout", "20", "--max-time", "600",
           "--retry", "1", "-o", dst, url, (char *) 0);
    _exit(127);
  }
  if (waitpid(pid, &st, 0) < 0) return -1;
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return -1;
  return 0;
}

/* ================================================================ 校验 */

static int is_elf(const char *path)
{
  unsigned char m[4];
  FILE *f = fopen(path, "rb");
  size_t n;
  if (!f) return 0;
  n = fread(m, 1, 4, f);
  fclose(f);
  return n == 4 && m[0] == 0x7f && m[1] == 'E' && m[2] == 'L' && m[3] == 'F';
}

/* 在文件里找符号名字符串（与加载器 dlsym 判据一致） */
static int has_symbol(const char *path, const char *sym)
{
  FILE *f = fopen(path, "rb");
  size_t sl = strlen(sym);
  static char buf[65536 + 256];
  size_t keep = 0, r;
  int found = 0;

  if (!f || sl == 0) { if (f) fclose(f); return 0; }
  while ((r = fread(buf + keep, 1, 65536, f)) > 0) {
    size_t total = keep + r, i;
    for (i = 0; i + sl <= total; i++) {
      if (memcmp(buf + i, sym, sl) == 0) { found = 1; break; }
    }
    if (found) break;
    keep = (total >= sl - 1) ? sl - 1 : total;
    memmove(buf, buf + total - keep, keep);
  }
  fclose(f);
  return found;
}

static int sha256_of(const char *path, char out[65])
{
  char cmd[1200], buf[256];
  FILE *p;

  out[0] = 0;
  snprintf(cmd, sizeof(cmd), "sha256sum \"%s\" 2>/dev/null", path);
  p = popen(cmd, "r");
  if (!p) return -1;
  if (!fgets(buf, sizeof(buf), p)) { pclose(p); return -1; }
  pclose(p);
  if (strlen(buf) < 64) return -1;
  memcpy(out, buf, 64);
  out[64] = 0;
  return 0;
}

/* ================================================================ 数据库 */

static int db_get(const char *name, char *url, size_t urlsz, char *sha, size_t shasz)
{
  FILE *f = fopen(DB_FILE, "r");
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int ok = 0;

  if (!f) return 0;
  while ((n = getline(&line, &cap, f)) > 0) {
    char nm[160] = {0}, u[1200] = {0}, s[160] = {0};
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (line[0] == 0 || line[0] == '#') continue;
    sscanf(line, "%159[^\t]\t%1199[^\t]\t%159[^\t]", nm, u, s);
    if (strcmp(nm, name) == 0) {
      if (urlsz) snprintf(url, urlsz, "%s", u);
      if (shasz) snprintf(sha, shasz, "%s", s);
      ok = 1;
      break;
    }
  }
  free(line);
  fclose(f);
  return ok;
}

static void db_put(const char *name, const char *url, const char *sha)
{
  char tmp[1200];
  FILE *in, *out;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int done = 0;

  snprintf(tmp, sizeof(tmp), "%s.new", DB_FILE);
  out = fopen(tmp, "w");
  if (!out) return;
  in = fopen(DB_FILE, "r");
  if (in) {
    while ((n = getline(&line, &cap, in)) > 0) {
      char nm[160] = {0};
      while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
      if (line[0] == 0) continue;
      sscanf(line, "%159[^\t]", nm);
      if (strcmp(nm, name) == 0) {
        if (!done) { fprintf(out, "%s\t%s\t%s\n", name, url, sha); done = 1; }
        continue;
      }
      fprintf(out, "%s\n", line);
    }
    free(line);
    fclose(in);
  }
  if (!done) fprintf(out, "%s\t%s\t%s\n", name, url, sha);
  fclose(out);
  rename(tmp, DB_FILE);
}

static void db_del(const char *name)
{
  char tmp[1200];
  FILE *in, *out;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;

  if (access(DB_FILE, F_OK) != 0) return;
  snprintf(tmp, sizeof(tmp), "%s.new", DB_FILE);
  out = fopen(tmp, "w");
  if (!out) return;
  in = fopen(DB_FILE, "r");
  if (in) {
    while ((n = getline(&line, &cap, in)) > 0) {
      char nm[160] = {0};
      while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
      if (line[0] == 0) continue;
      sscanf(line, "%159[^\t]", nm);
      if (strcmp(nm, name) == 0) continue;
      fprintf(out, "%s\n", line);
    }
    free(line);
    fclose(in);
  }
  fclose(out);
  rename(tmp, DB_FILE);
}

/* ================================================================ 索引
 *
 * tpm.txt 是「派生文件」：它汇总所有已注册源里各个插件的链接。
 * 每个源抓下来的索引原文存 cache/<源名>.txt，
 * 源的 base 地址记在 sources.txt。
 * 每次源增删/刷新后由 rebuild_index() 重新生成 tpm.txt，
 * 其中的相对 URL 会按所属源的 base 地址展开成绝对 URL。
 * 用户不需要手工维护 tpm.txt。
 */

/* 取某个源在 sources.txt 里登记的 base url */
static int src_base_url(const char *name, char *out, size_t outsz)
{
  FILE *f = fopen(SRC_FILE, "r");
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int ok = 0;

  if (!f) return 0;
  while ((n = getline(&line, &cap, f)) > 0) {
    char nm[160] = {0}, u[1200] = {0};
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (line[0] == 0 || line[0] == '#') continue;
    sscanf(line, "%159s %1199s", nm, u);
    if (strcmp(nm, name) == 0 && u[0]) {
      snprintf(out, outsz, "%s", u);
      ok = 1;
      break;
    }
  }
  free(line);
  fclose(f);
  return ok;
}

/* 相对路径按 base 拼成绝对 URL */
static void url_join(const char *base, const char *rel, char *out, size_t outsz)
{
  const char *slash;

  if (!rel || !rel[0]) { if (outsz) out[0] = 0; return; }
  if (strstr(rel, "://") || rel[0] == '/') { snprintf(out, outsz, "%s", rel); return; }
  if (!base || !base[0]) { snprintf(out, outsz, "%s", rel); return; }

  slash = strrchr(base, '/');
  if (slash && slash != base) {
    size_t d = (size_t) (slash - base) + 1;
    if (d >= outsz) d = outsz - 1;
    memcpy(out, base, d);
    out[d] = 0;
    snprintf(out + d, outsz - d, "%s", rel);
  } else {
    snprintf(out, outsz, "%s", rel);
  }
}

/* 解析一行 "name url" / "name=url" / "name<TAB>url" */
static int parse_entry(char *line, ssize_t n, char *nm, size_t nmsz,
                       char *rel, size_t relsz)
{
  char *p, *q, *e;
  size_t l, ul;

  while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
  p = line;
  while (*p == ' ' || *p == '\t') p++;
  if (*p == 0 || *p == '#') return 0;

  q = p;
  while (*q && *q != ' ' && *q != '\t' && *q != '=') q++;
  e = q;
  while (*e == ' ' || *e == '\t' || *e == '=') e++;
  if (*e == 0) return 0;

  l = (size_t) (q - p);
  if (l == 0 || l >= nmsz) return 0;
  memcpy(nm, p, l);
  nm[l] = 0;

  ul = strlen(e);
  while (ul > 0 && (e[ul - 1] == ' ' || e[ul - 1] == '\t')) e[--ul] = 0;
  /* 剥掉行尾注释： " <url>  #xxx" —— 只在空白之后出现 '#' 才算注释，
     这样 URL 里带 '#' 的 fragment 不会被误伤 */
  {
    size_t i;
    for (i = 0; i < ul; i++) {
      if (e[i] == '#' && (i == 0 || e[i - 1] == ' ' || e[i - 1] == '\t')) {
        ul = i;
        while (ul > 0 && (e[ul - 1] == ' ' || e[ul - 1] == '\t')) ul--;
        e[ul] = 0;
        break;
      }
    }
  }
  if (ul == 0 || ul >= relsz) return 0;
  memcpy(rel, e, ul + 1);
  return 1;
}

static int index_lookup(const char *path, const char *name, char *url, size_t urlsz)
{
  FILE *f = fopen(path, "r");
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int found = 0;

  if (!f) return 0;
  while ((n = getline(&line, &cap, f)) > 0) {
    char nm[200], u[1200];
    if (!parse_entry(line, n, nm, sizeof(nm), u, sizeof(u))) continue;
    if (strcmp(nm, name) == 0) {
      snprintf(url, urlsz, "%s", u);
      found = 1;
      break;
    }
  }
  free(line);
  fclose(f);
  return found;
}

/* 把各源缓存合并重建成 tpm.txt，返回条目数 */
static int rebuild_index(void)
{
  char tmp[1200];
  FILE *out, *sf;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int total = 0;

  snprintf(tmp, sizeof(tmp), "%s.new", INDEX_FILE);
  out = fopen(tmp, "w");
  if (!out) return -1;
  fprintf(out, "# 本文件由 tpm 自动生成，请勿手工编辑\n");
  fprintf(out, "# 格式: <名字> <url> [#source=<源名>]\n");

  sf = fopen(SRC_FILE, "r");
  if (sf) {
    while ((n = getline(&line, &cap, sf)) > 0) {
      char src[160] = {0}, base[1200] = {0}, cache[1200];
      FILE *cf;
      char *cl = NULL;
      size_t ccap = 0;
      ssize_t cn;

      while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
      if (line[0] == 0 || line[0] == '#') continue;
      if (sscanf(line, "%159s %1199s", src, base) < 1) continue;

      snprintf(cache, sizeof(cache), "%s/%s.txt", CACHE_DIR, src);
      cf = fopen(cache, "r");
      if (!cf) continue;
      while ((cn = getline(&cl, &ccap, cf)) > 0) {
        char nm[200], rel[1200], abs[1300];
        if (!parse_entry(cl, cn, nm, sizeof(nm), rel, sizeof(rel))) continue;
        url_join(base, rel, abs, sizeof(abs));
        fprintf(out, "%s\t%s\t#source=%s\n", nm, abs, src);
        total++;
      }
      free(cl);
      fclose(cf);
    }
    free(line);
    fclose(sf);
  }
  fclose(out);
  rename(tmp, INDEX_FILE);
  return total;
}

/* 查插件地址：先查生成的索引，再回退扫各源缓存 */
static int find_url(const char *name, char *url, size_t urlsz)
{
  DIR *d;

  if (index_lookup(INDEX_FILE, name, url, urlsz)) return 1;

  d = opendir(CACHE_DIR);
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
      char p[1200], src[200], base[1200], rel[1200], abs[1300];
      size_t l;

      if (e->d_name[0] == '.') continue;
      l = strlen(e->d_name);
      if (l < 5 || strcmp(e->d_name + l - 4, ".txt") != 0) continue;
      if (l - 4 >= sizeof(src)) continue;
      memcpy(src, e->d_name, l - 4);
      src[l - 4] = 0;

      snprintf(p, sizeof(p), "%s/%s", CACHE_DIR, e->d_name);
      if (index_lookup(p, name, rel, sizeof(rel))) {
        src_base_url(src, base, sizeof(base));
        url_join(base, rel, abs, sizeof(abs));
        snprintf(url, urlsz, "%s", abs);
        closedir(d);
        return 1;
      }
    }
    closedir(d);
  }
  return 0;
}

/* ================================================================ source */

/* 拉取单个源的索引原文到 cache */
static int src_fetch(const char *name, const char *url)
{
  char cache[1200];
  ensure_dirs();
  snprintf(cache, sizeof(cache), "%s/%s.txt", CACHE_DIR, name);
  if (do_download(url, cache) != 0) { remove(cache); return -1; }
  return 0;
}

static void src_put(const char *name, const char *url)
{
  char tmp[1200];
  FILE *in, *out;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int done = 0;
  int ok, cnt;

  ensure_dirs();
  snprintf(tmp, sizeof(tmp), "%s.new", SRC_FILE);
  out = fopen(tmp, "w");
  if (!out) return;
  in = fopen(SRC_FILE, "r");
  if (in) {
    while ((n = getline(&line, &cap, in)) > 0) {
      char nm[160] = {0};
      while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
      if (line[0] == 0 || line[0] == '#') continue;
      sscanf(line, "%159s", nm);
      if (strcmp(nm, name) == 0) {
        if (!done) { fprintf(out, "%s\t%s\n", name, url); done = 1; }
        continue;
      }
      fprintf(out, "%s\n", line);
    }
    free(line);
    fclose(in);
  }
  if (!done) fprintf(out, "%s\t%s\n", name, url);
  fclose(out);
  rename(tmp, SRC_FILE);

  ok = (src_fetch(name, url) == 0);
  if (ok) printf("  已拉取源索引\n");
  else printf("  \033[33m警告\033[0m: 源索引拉取失败，可用 tpm source update %s 重试\n", name);

  cnt = rebuild_index();
  printf("  索引已重建: %d 个插件条目 -> %s\n", cnt, INDEX_FILE);
}

static void src_del(const char *name)
{
  char tmp[1200], cache[1200];
  FILE *in, *out;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;

  if (access(SRC_FILE, F_OK) == 0) {
    snprintf(tmp, sizeof(tmp), "%s.new", SRC_FILE);
    out = fopen(tmp, "w");
    if (out) {
      in = fopen(SRC_FILE, "r");
      if (in) {
        while ((n = getline(&line, &cap, in)) > 0) {
          char nm[160] = {0};
          while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
          if (line[0] == 0) continue;
          sscanf(line, "%159s", nm);
          if (strcmp(nm, name) == 0) continue;
          fprintf(out, "%s\n", line);
        }
        free(line);
        fclose(in);
      }
      fclose(out);
      rename(tmp, SRC_FILE);
    }
  }
  snprintf(cache, sizeof(cache), "%s/%s.txt", CACHE_DIR, name);
  remove(cache);
  rebuild_index();
}

/* 刷新所有源（或指定源）的缓存，然后重建索引 */
static int src_update(const char *only)
{
  FILE *f;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int bad = 0;

  ensure_dirs();
  f = fopen(SRC_FILE, "r");
  if (!f) { printf("没有注册任何源\n"); return 1; }
  while ((n = getline(&line, &cap, f)) > 0) {
    char nm[160] = {0}, u[1200] = {0};
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (line[0] == 0 || line[0] == '#') continue;
    if (sscanf(line, "%159s %1199s", nm, u) < 2) continue;
    if (only && strcmp(only, nm) != 0) continue;
    if (src_fetch(nm, u) == 0) {
      printf("  %-20s 已更新\n", nm);
    } else {
      printf("  %-20s \033[31m失败\033[0m\n", nm);
      bad++;
    }
  }
  free(line);
  fclose(f);
  printf("索引已重建: %d 个插件条目\n", rebuild_index());
  return bad ? 1 : 0;
}

/* ================================================================ 安装 */

static void derive_name_from_url(const char *url, char *out, size_t outsz)
{
  const char *p = strrchr(url, '/');
  char base[256];

  if (p) p++;
  else p = url;
  snprintf(base, sizeof(base), "%s", p);
  { char *q = strpbrk(base, "?#"); if (q) *q = 0; }
  norm_name(base, out, outsz);
  if (!valid_name(out) || out[0] == 0) snprintf(out, outsz, "plugin");
}

static int install_from(const char *url, const char *name, int is_upgrade)
{
  char tmp[1200], dst[1200], sha_new[65], sha_old[160] = {0}, oldurl[1200] = {0};
  int st, was_disabled;

  tmppath(tmp, sizeof(tmp), "dl");
  remove(tmp);

  if (do_download(url, tmp) != 0) {
    fprintf(stderr, "  \033[31m失败\033[0m: 下载失败 -> %s\n", url);
    remove(tmp);
    return 1;
  }
  if (!is_elf(tmp)) {
    fprintf(stderr, "  \033[31m拒绝\033[0m: 不是 ELF 文件\n");
    remove(tmp);
    return 1;
  }
  if (!has_symbol(tmp, SYM_DISPATCH)) {
    fprintf(stderr, "  \033[31m拒绝\033[0m: 未导出 %s，不是合法插件\n", SYM_DISPATCH);
    remove(tmp);
    return 1;
  }
  if (sha256_of(tmp, sha_new) != 0) sha_new[0] = 0;

  if (is_upgrade) {
    if (db_get(name, oldurl, sizeof(oldurl), sha_old, sizeof(sha_old))) {
      if (sha_old[0] && sha_new[0] && strcmp(sha_old, sha_new) == 0) {
        printf("  %-24s 已是最新\n", name);
        remove(tmp);
        return 0;
      }
    }
  }

  st = plugin_state(name);
  was_disabled = (st == 0);

  snprintf(dst, sizeof(dst), "%s/%s.so", PLUGIN_DIR, name);
  remove(dst);
  chmod(tmp, 0755);
  if (rename(tmp, dst) != 0) {
    fprintf(stderr, "  \033[31m失败\033[0m: 无法写入 %s (%s)\n", dst, strerror(errno));
    remove(tmp);
    return 1;
  }
  if (was_disabled) {
    char dis[1200];
    snprintf(dis, sizeof(dis), "%s/%s.so.disabled", PLUGIN_DIR, name);
    remove(dis);
    rename(dst, dis);
  }
  db_put(name, url, sha_new);

  if (is_upgrade)
    printf("  %-24s 已更新  %s\n", name, sha_new[0] ? sha_new : "-");
  else
    printf("  \033[32m已安装\033[0m %-20s (%s)%s\n",
           name, was_disabled ? "禁用" : "启用",
           was_disabled ? " —— 原本为禁用状态，保持禁用" : "");
  return 0;
}

/* ================================================================ 命令 */

static int looks_like_url(const char *s)
{
  if (!s) return 0;
  if (strstr(s, "://")) return 1;
  if (s[0] == '/') return 1;
  if (s[0] == '.' && s[1] == '/') return 1;
  return 0;
}

static void cmd_list(void)
{
  DIR *d = opendir(PLUGIN_DIR);
  struct dirent *e;
  int cnt = 0;

  if (!d) {
    fprintf(stderr, "无法读取插件目录: %s\n", PLUGIN_DIR);
    return;
  }
  printf("%-24s %-6s %-10s %s\n", "名称", "状态", "大小", "来源");
  printf("--------------------------------------------------------------------------\n");
  while ((e = readdir(d)) != NULL) {
    char name[256], path[1200], url[1200] = {0}, sha[160] = {0};
    struct stat sb;
    int disabled;

    if (e->d_name[0] == '.') continue;
    if (e->d_type == DT_DIR) continue;
    snprintf(path, sizeof(path), "%s/%s", PLUGIN_DIR, e->d_name);
    if (stat(path, &sb) != 0) continue;
    if (!S_ISREG(sb.st_mode)) continue;

    disabled = 0;
    {
      size_t l = strlen(e->d_name);
      if (l > 9 && strcmp(e->d_name + l - 9, ".disabled") == 0) disabled = 1;
    }
    norm_name(e->d_name, name, sizeof(name));
    db_get(name, url, sizeof(url), sha, sizeof(sha));
    printf("%-24s %-6s %-10lld %s\n", name,
           disabled ? "禁用" : "启用",
           (long long) sb.st_size,
           url[0] ? url : "-");
    cnt++;
  }
  closedir(d);
  if (cnt == 0) printf("(插件目录为空)\n");
  else printf("--------------------------------------------------------------------------\n共 %d 个\n", cnt);
}

static int cmd_enable(const char *raw)
{
  char name[256], a[1200], b[1200];
  norm_name(raw, name, sizeof(name));
  if (!valid_name(name)) { fprintf(stderr, "非法插件名: %s\n", raw); return 1; }

  snprintf(a, sizeof(a), "%s/%s.so", PLUGIN_DIR, name);
  snprintf(b, sizeof(b), "%s/%s.so.disabled", PLUGIN_DIR, name);
  if (access(a, F_OK) == 0) { printf("%s 已经是启用状态\n", name); return 0; }
  if (access(b, F_OK) != 0) { fprintf(stderr, "没有这个插件: %s\n", name); return 1; }
  if (rename(b, a) != 0) { fprintf(stderr, "启用失败: %s\n", strerror(errno)); return 1; }
  printf("\033[32m已启用\033[0m %s\n", name);
  return 0;
}

static int cmd_disable(const char *raw)
{
  char name[256], a[1200], b[1200];
  norm_name(raw, name, sizeof(name));
  if (!valid_name(name)) { fprintf(stderr, "非法插件名: %s\n", raw); return 1; }

  snprintf(a, sizeof(a), "%s/%s.so", PLUGIN_DIR, name);
  snprintf(b, sizeof(b), "%s/%s.so.disabled", PLUGIN_DIR, name);
  if (access(b, F_OK) == 0) { printf("%s 已经是禁用状态\n", name); return 0; }
  if (access(a, F_OK) != 0) { fprintf(stderr, "没有这个插件: %s\n", name); return 1; }
  if (rename(a, b) != 0) { fprintf(stderr, "禁用失败: %s\n", strerror(errno)); return 1; }
  printf("\033[32m已禁用\033[0m %s\n", name);
  return 0;
}

static int cmd_remove(const char *raw)
{
  char name[256], a[1200], b[1200];
  int hit = 0;
  norm_name(raw, name, sizeof(name));
  if (!valid_name(name)) { fprintf(stderr, "非法插件名: %s\n", raw); return 1; }

  snprintf(a, sizeof(a), "%s/%s.so", PLUGIN_DIR, name);
  snprintf(b, sizeof(b), "%s/%s.so.disabled", PLUGIN_DIR, name);
  if (access(a, F_OK) == 0) { if (remove(a) == 0) hit = 1; }
  if (access(b, F_OK) == 0) { if (remove(b) == 0) hit = 1; }
  if (!hit) { fprintf(stderr, "没有这个插件: %s\n", name); return 1; }
  db_del(name);
  printf("\033[32m已卸载\033[0m %s\n", name);
  return 0;
}

static int cmd_install(int argc, char **argv)
{
  char name[256], url[1200];

  if (argc < 1) {
    fprintf(stderr, "用法: tpm install <url> [name]  或  tpm install <name>\n");
    return 1;
  }

  if (looks_like_url(argv[0])) {
    snprintf(url, sizeof(url), "%s", argv[0]);
    if (argc >= 2) norm_name(argv[1], name, sizeof(name));
    else derive_name_from_url(url, name, sizeof(name));
    if (!valid_name(name)) { fprintf(stderr, "非法插件名: %s\n", name); return 1; }
    printf("安装 %s <- %s\n", name, url);
    return install_from(url, name, 0);
  }

  norm_name(argv[0], name, sizeof(name));
  if (!valid_name(name)) { fprintf(stderr, "非法插件名: %s\n", argv[0]); return 1; }
  if (!find_url(name, url, sizeof(url))) {
    fprintf(stderr, "在索引里找不到 %s\n", name);
    fprintf(stderr, "  本地索引: %s\n", INDEX_FILE);
    fprintf(stderr, "  可用 tpm source add <name> <url> 添加远端索引\n");
    return 1;
  }
  printf("安装 %s <- %s\n", name, url);
  return install_from(url, name, 0);
}

static int cmd_upgrade(void)
{
  FILE *f = fopen(DB_FILE, "r");
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  int total = 0, bad = 0;

  if (!f) { printf("没有已安装记录，无需升级\n"); return 0; }
  printf("检查更新...\n");
  while ((n = getline(&line, &cap, f)) > 0) {
    char nm[160] = {0}, u[1200] = {0}, s[160] = {0};
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (line[0] == 0 || line[0] == '#') continue;
    sscanf(line, "%159[^\t]\t%1199[^\t]\t%159[^\t]", nm, u, s);
    if (!valid_name(nm) || u[0] == 0) continue;
    total++;
    if (install_from(u, nm, 1) != 0) bad++;
  }
  free(line);
  fclose(f);

  if (total == 0) printf("没有可升级的插件\n");
  else if (bad) printf("完成: %d 个插件, %d 个失败\n", total, bad);
  else printf("完成: %d 个插件\n", total);
  return bad ? 1 : 0;
}

static int cmd_source(int argc, char **argv)
{
  if (argc < 1) { fprintf(stderr, "用法: tpm source add|remove|list\n"); return 1; }

  if (strcmp(argv[0], "add") == 0) {
    char name[256], url[1200];
    if (argc < 3) { fprintf(stderr, "用法: tpm source add <name> <url>\n"); return 1; }
    norm_name(argv[1], name, sizeof(name));
    if (!valid_name(name)) { fprintf(stderr, "非法源名: %s\n", argv[1]); return 1; }
    snprintf(url, sizeof(url), "%s", argv[2]);
    src_put(name, url);
    printf("\033[32m已添加源\033[0m %s -> %s\n", name, url);
    return 0;
  }
  if (strcmp(argv[0], "remove") == 0 || strcmp(argv[0], "rm") == 0) {
    char name[256];
    if (argc < 2) { fprintf(stderr, "用法: tpm source remove <name>\n"); return 1; }
    norm_name(argv[1], name, sizeof(name));
    src_del(name);
    printf("\033[32m已移除源\033[0m %s\n", name);
    return 0;
  }
  if (strcmp(argv[0], "update") == 0 || strcmp(argv[0], "up") == 0) {
    return src_update(argc >= 2 ? argv[1] : NULL);
  }
  if (strcmp(argv[0], "list") == 0 || strcmp(argv[0], "ls") == 0) {
    FILE *f = fopen(SRC_FILE, "r");
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    int cnt = 0;
    printf("%-20s %s\n", "源名称", "索引地址");
    printf("--------------------------------------------------------------------------\n");
    if (f) {
      while ((n = getline(&line, &cap, f)) > 0) {
        char nm[160] = {0}, u[1200] = {0};
        char cache[1200];
        int items = 0;
        FILE *cf;

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (line[0] == 0 || line[0] == '#') continue;
        sscanf(line, "%159s %1199[^\n]", nm, u);
        snprintf(cache, sizeof(cache), "%s/%s.txt", CACHE_DIR, nm);

        cf = fopen(cache, "r");
        if (cf) {
          char *cl = NULL;
          size_t ccap = 0;
          ssize_t cn;
          while ((cn = getline(&cl, &ccap, cf)) > 0) {
            char a[200], b[1200];
            if (parse_entry(cl, cn, a, sizeof(a), b, sizeof(b))) items++;
          }
          free(cl);
          fclose(cf);
        }

        printf("%-20s %-52s %s  条目 %d\n", nm, u,
               cf ? "[已缓存]" : "[未缓存]", items);
        cnt++;
      }
      free(line);
      fclose(f);
    }
    if (cnt == 0) printf("(没有注册任何源)\n");
    else printf("--------------------------------------------------------------------------\n共 %d 个源\n", cnt);
    printf("\n汇总索引: %s %s\n", INDEX_FILE,
           access(INDEX_FILE, F_OK) == 0 ? "[已生成]" : "[未生成]");
    return 0;
  }
  fprintf(stderr, "未知子命令: source %s\n", argv[0]);
  return 1;
}

static void usage(void)
{
  printf(
    "tpm -- Termux Plugin Manager\n"
    "\n"
    "用法:\n"
    "  tpm install <url> [name]      从 URL / 本地路径安装\n"
    "  tpm install [name]            从索引安装\n"
    "  tpm list                      列出已安装插件\n"
    "  tpm enable  <name>            启用插件\n"
    "  tpm disable <name>            禁用插件\n"
    "  tpm remove  <name>            卸载插件\n"
    "  tpm upgrade                   升级全部已安装插件\n"
    "  tpm source add <name> <url>   添加索引源（自动拉取并汇总）\n"
    "  tpm source update [name]      刷新源索引并重建 tpm.txt\n"
    "  tpm source remove <name>      移除索引源\n"
    "  tpm source list               列出索引源\n"
    "\n"
    "说明:\n"
    "  tpm.txt 是自动生成的汇总索引，内容是各源里插件文件的链接，\n"
    "  请勿手工编辑。源索引格式: 每行 `<名字> <url 或相对路径>`。\n"
    "\n"
    "目录:\n"
    "  插件目录  %s\n"
    "  汇总索引  %s\n"
    "  管理数据  %s\n",
    PLUGIN_DIR, INDEX_FILE, TPM_D);
}

int main(int argc, char **argv)
{
  if (argc < 2) { usage(); return 1; }

  ensure_dirs();

  if (strcmp(argv[1], "install") == 0 || strcmp(argv[1], "i") == 0)
    return cmd_install(argc - 2, argv + 2);
  if (strcmp(argv[1], "list") == 0 || strcmp(argv[1], "ls") == 0)
    { cmd_list(); return 0; }
  if (strcmp(argv[1], "enable") == 0)
    { if (argc < 3) { fprintf(stderr, "用法: tpm enable <name>\n"); return 1; } return cmd_enable(argv[2]); }
  if (strcmp(argv[1], "disable") == 0)
    { if (argc < 3) { fprintf(stderr, "用法: tpm disable <name>\n"); return 1; } return cmd_disable(argv[2]); }
  if (strcmp(argv[1], "remove") == 0 || strcmp(argv[1], "rm") == 0)
    { if (argc < 3) { fprintf(stderr, "用法: tpm remove <name>\n"); return 1; } return cmd_remove(argv[2]); }
  if (strcmp(argv[1], "upgrade") == 0 || strcmp(argv[1], "up") == 0)
    return cmd_upgrade();
  if (strcmp(argv[1], "source") == 0)
    return cmd_source(argc - 2, argv + 2);
  if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)
    { usage(); return 0; }

  fprintf(stderr, "未知命令: %s\n\n", argv[1]);
  usage();
  return 1;
}
