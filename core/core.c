/* bash 插件宿主核心
 *
 * 一个可注入到 bash 可执行文件里的通用插件框架：
 *   1. hook id 使用 0xGGNNNN 编码（GG=分组，NNNN=组内序号 16 位），按阶段分组
 *   2. ctx_generic 等上下文结构在末尾追加字段（旧插件偏移不变）
 *   3. 专用 ctx 封装：stream / builtin / exec / result
 *   4. 插件元数据（trans_plugin_get_info）：订阅表 + priority 排序
 *   5. HOOK_DEFER 延迟队列
 *   6. 导出 trans_core_getenv / trans_core_log / trans_core_defer
 *   7. 全部静态状态由 ensure_init 显式初始化（.trans_bss 无 C 初始化器）
 */

typedef unsigned int u32;
typedef unsigned long u64;
typedef unsigned long size_t_x;

/* ================================================================= ABI */
#define TRANS_PLUGIN_ABI_VERSION 5

typedef struct hook_ctx {
  u32 hook_id; u32 abi_version; void *plugin_priv; int interrupted; void *opaque;
} hook_ctx;

typedef struct ctx_generic {
  /* ---- 以下字段偏移与 ABI 4 完全一致，旧插件不受影响 ---- */
  hook_ctx base;
  const char *text; u64 text_len; char *out_text;
  const char *path; char *out_path;
  const char *name; char *out_name;
  long value; long *out_value;
  int flag; int *out_flag;
  const char *buf; u64 buf_len; char *out_buf; u64 out_buf_len;
  int argc; char **argv; char **out_argv;
  void *ptr; void *out_ptr;
  int skip; int ret; int err;
  /* ---- ABI 5 追加：一律追加在末尾 ---- */
  const char *cmdline;   /* 完整命令行 */
  const char *cwd;       /* 当前工作目录 */
  int pid; int ppid; int uid; int gid;
  int stage;             /* 0=PRE 1=POST 2=MID */
  int rv_in; int rv_out;
  int pipe_index; int pipe_count;
  int job_pid;
  u64 seq;               /* 单调递增调用序号 */
  u64 t_in_ns; u64 t_out_ns;
  int depth;             /* 嵌套深度 */
  void *self;            /* == this */
} ctx_generic;

/* 0x05xx 标准流 */
typedef struct ctx_stream {
  hook_ctx base;
  int fd;
  const char *buf; u64 len;
  char *out_buf; u64 out_len;
  int eof;
  const char *cmd;
} ctx_stream;

/* 0x0Cxx 内建 */
typedef struct ctx_builtin {
  hook_ctx base;
  const char *name;
  int argc; char **argv;
  int ret; int skip_flag;
} ctx_builtin;

/* 0x10xx exec */
typedef struct ctx_exec {
  hook_ctx base;
  const char *orig_path;
  char *resolved_path;
  char *new_path;
  int argc; char **argv; char **new_argv;
  char **envp; char **final_envp;
  const char *ld_preload_append;
  const char *ld_library_append;
  const char *env_add[16];
  const char *env_del[16];
  int no_exec; int exit_code; int err; u32 flags;
} ctx_exec;

/* 0x0Dxx 结果 */
typedef struct ctx_result {
  hook_ctx base;
  const char *cmd;
  int exit_code;
  const char *out; u64 out_len;
  const char *err; u64 err_len;
} ctx_result;

/* hook_action */
#define HOOK_PASS 0
#define HOOK_MODIFIED 1
#define HOOK_REPLACE 2
#define HOOK_CANCEL 3
#define HOOK_VETO 4
#define HOOK_DEFER 5

/* 插件元数据 */
typedef struct trans_plugin_info {
  u32 abi_version;
  const char *name;
  const char *description;
  const char *after;
  const char *before;
  int priority;
  const u32 *subscribes;   /* 0 结尾，NULL = 订阅全部 */
  const char *archs;
} trans_plugin_info;

/* ---- hook 编号（0xGGNNNN，组内 16 位序号，每组 65536 个），与 trans_plugin.h 对齐 ---- */
/* 0x00xx 生命周期 */
#define HOOK_SHELL_START            0x0001
#define HOOK_SHELL_EXIT             0x0002
#define HOOK_SHELL_INIT_ENV         0x0003
#define HOOK_PROMPT_PRE             0x0004
#define HOOK_PROMPT_POST            0x0005
#define HOOK_SHELL_LOOP             0x0006
#define HOOK_PROMPT_TEXT            0x0009
/* 0x01xx 行解析 */
#define HOOK_LINE_READ              0x0101
#define HOOK_LINE_TOKENIZE          0x0102
#define HOOK_LINE_PARSE_PRE         0x0103
#define HOOK_LINE_PARSE_POST        0x0104
#define HOOK_LINE_ALIAS_EXPAND      0x0105
#define HOOK_HEREDOC_READ           0x0106
/* 0x02xx 展开 */
#define HOOK_EXPAND_PRE             0x0201
#define HOOK_EXPAND_POST            0x0202
#define HOOK_EXPAND_TILDE           0x0203
#define HOOK_EXPAND_PARAM           0x0204
#define HOOK_EXPAND_ARITH           0x0205
#define HOOK_EXPAND_CMDSUB          0x0206
#define HOOK_EXPAND_GLOB            0x0207
#define HOOK_EXPAND_BRACE           0x0208
#define HOOK_EXPAND_STRING          0x0209
/* 0x03xx 命令执行 */
#define HOOK_CMD_PRE_EXEC           0x0301
#define HOOK_CMD_POST_EXEC          0x0302
#define HOOK_CMD_LOOKUP             0x0303
#define HOOK_CMD_NOTFOUND           0x0304
#define HOOK_CMD_FORK_PRE           0x0305
#define HOOK_CMD_FORK_POST          0x0306
/* 0x04xx 参数/环境 */
#define HOOK_ARGV_REWRITE           0x0401
#define HOOK_ENVP_BUILD             0x0402
#define HOOK_ENV_GET                0x0403
#define HOOK_ENV_SET                0x0404
#define HOOK_ENV_UNSET              0x0405
#define HOOK_CWD_CHANGE             0x0406
#define HOOK_ENV_EXPORT             0x0407
/* 0x05xx 标准流 */
#define HOOK_STDOUT_WRITE           0x0501
#define HOOK_STDERR_WRITE           0x0502
#define HOOK_STDIN_READ             0x0503
#define HOOK_STDOUT_TRANSFORM       0x0504
#define HOOK_STDERR_TRANSFORM       0x0505
#define HOOK_STREAM_FLUSH           0x0506
#define HOOK_CAP_BEGIN              0x0507
#define HOOK_CAP_END                0x0508
/* 0x06xx 管道/重定向 */
#define HOOK_PIPE_CREATE            0x0601
#define HOOK_PIPE_CLOSE             0x0602
#define HOOK_REDIR_OPEN             0x0603
#define HOOK_REDIR_CLOSE            0x0604
#define HOOK_REDIR_EXPAND           0x0605
/* 0x07xx 作业控制 */
#define HOOK_JOB_CREATE             0x0701
#define HOOK_JOB_REAP               0x0702
#define HOOK_JOB_SUSPEND            0x0703
#define HOOK_JOB_RESUME             0x0704
#define HOOK_JOB_WAIT               0x0705
#define HOOK_PIPELINE_STOP          0x0706
/* 0x08xx 信号 */
#define HOOK_SIGNAL_RAISE           0x0801
#define HOOK_SIGNAL_HANDLE          0x0802
#define HOOK_SIGNAL_TRAP_RUN        0x0803
#define HOOK_SIGNAL_SETUP           0x0804
/* 0x09xx readline */
#define HOOK_RL_LINE_READ           0x0901
#define HOOK_RL_COMPLETE            0x0902
#define HOOK_RL_HISTORY             0x0903
#define HOOK_RL_INIT                0x0904
/* 0x0Axx 历史 */
#define HOOK_HISTORY_ADD            0x0A01
#define HOOK_HISTORY_EXPAND         0x0A02
/* 0x0Bxx 错误 */
#define HOOK_ERROR_REPORT           0x0B01
#define HOOK_ERROR_FILE             0x0B02
#define HOOK_ERROR_INTERNAL         0x0B03
#define HOOK_ERROR_CHKWRITE         0x0B04
/* 0x0Cxx 内建 */
#define HOOK_BUILTIN_PRE            0x0C01
#define HOOK_BUILTIN_POST           0x0C02
/* 0x0Dxx 结果/退出码 */
#define HOOK_EXIT_CODE_MODIFY       0x0D01
#define HOOK_RESULT_REPLACE         0x0D02
#define HOOK_PIPESTATUS_SET         0x0D03
/* 0x0Exx 调试/追踪 */
#define HOOK_XTRACE_EMIT            0x0E01
/* 0x0Fxx 用户预留 */
#define HOOK_USER_BASE              0x0F00
/* 0x10xx 执行路径/动态链接 */
#define HOOK_EXEC_PATH_OVERRIDE     0x1001
#define HOOK_EXEC_ARGV_REWRITE      0x1002
#define HOOK_EXEC_ENVP_BUILD        0x1003
#define HOOK_EXEC_DLINK_ENV         0x1004
#define HOOK_EXEC_PRE               0x1005
#define HOOK_EXEC_FAIL              0x1006
/* 0x11xx GPU */
#define HOOK_GPU_CONTEXT_CREATE     0x1101
#define HOOK_GPU_SWAP_PRE           0x1102
#define HOOK_GPU_ENV_INJECT         0x1103
#define HOOK_FRAMEBUFFER_ATTACH     0x1104
/* 0x12xx CPU 特性 */
#define HOOK_CPU_HWCAP_QUERY        0x1201
#define HOOK_CPUINFO_OVERRIDE       0x1202
#define HOOK_CPU_SIGILL             0x1203
/* 0x13xx 指令代理 */
#define HOOK_INSN_DECODE            0x1301
#define HOOK_INSN_EXEC              0x1302
/* 0x14xx 变量系统 */
#define HOOK_VAR_BIND               0x1401
#define HOOK_VAR_FIND               0x1402
#define HOOK_VAR_UNBIND             0x1403
#define HOOK_VAR_EXPORT_ENV         0x1404
/* 0x15xx 内建细目 */
#define HOOK_BUILTIN_SET            0x1511
#define HOOK_BUILTIN_UNSET          0x1512
#define HOOK_BUILTIN_DECLARE        0x1513
#define HOOK_BUILTIN_ALIAS          0x1514
#define HOOK_BUILTIN_EXPORT         0x1515
#define HOOK_BUILTIN_READ           0x1516
#define HOOK_BUILTIN_SOURCE         0x1517
#define HOOK_BUILTIN_EVAL           0x1518
#define HOOK_BUILTIN_COMMAND        0x1519
#define HOOK_BUILTIN_TYPE           0x151A
#define HOOK_BUILTIN_HISTORY        0x151B
#define HOOK_BUILTIN_BG             0x151C
#define HOOK_BUILTIN_FG             0x151D
#define HOOK_BUILTIN_WAIT           0x151E
#define HOOK_BUILTIN_ENABLE         0x151F
#define HOOK_BUILTIN_LET            0x1520
#define HOOK_BUILTIN_MAPFILE        0x1521
#define HOOK_BUILTIN_KILL           0x1522
#define HOOK_BUILTIN_JOBS           0x1523
#define HOOK_BUILTIN_TRAP           0x1524
/* 0x16xx 深度入口（组内 16 位序号，id > 0xFFFF，跳板用 movz+movk 两条装） */
#define HOOK_DEEP_TOP_CLEANUP       0x160001
#define HOOK_DEEP_THROW_TOP         0x160002
#define HOOK_DEEP_INIT_TRAPS        0x160003
#define HOOK_DEEP_INIT_SIGNALS      0x160004
#define HOOK_DEEP_EXPAND_UNSPLIT    0x160005
#define HOOK_DEEP_EXPAND_ASSIGN     0x160006
#define HOOK_DEEP_UNDO_REDIR        0x160007
#define HOOK_DEEP_WAIT_BG_PIDS      0x160008
#define HOOK_DEEP_VAR_SET_IF_NOT    0x160009
#define HOOK_DEEP_VAR_BIND_INT      0x16000A
#define HOOK_DEEP_PROMPT_LEVEL      0x16000B
#define HOOK_DEEP_NOTFOUND          0x16000C
#define HOOK_DEEP_ERANGE            0x16000D
#define HOOK_DEEP_FIND_USER_CMD     0x16000E
#define HOOK_DEEP_WORD_MAKE         0x16000F
#define HOOK_DEEP_WORD_FREE         0x160010

extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern void free(void *);
extern void *malloc(u64);
extern char *strdup(const char *);
extern void *memset(void *, int, u64);
extern u64 strlen(const char *);
extern int strncmp(const char *, const char *, u64);
extern int open(const char *, int, ...);
extern int close(int);
extern long read(int, void *, u64);
extern long write(int, const void *, u64);
extern long lseek(int, long, int);
extern int fflush(void *);
extern int dup(int);
extern int dup2(int, int);
extern int fcntl(int, int, ...);
extern int ioctl(int, unsigned long, ...);
struct winsize_x { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
#define TIOCGWINSZ_X 0x5413UL
#define TIOCSWINSZ_X 0x5414UL
#define TIOCSPTLCK_X 0x40045431UL
#define TIOCGPTN_X   0x80045430UL
struct termios_x { unsigned int c_iflag, c_oflag, c_cflag, c_lflag; unsigned char c_line, c_cc[32]; unsigned int c_ispeed, c_ospeed; };
#define TCGETS_X 0x5401UL
#define TCSETS_X 0x5402UL
extern int unlink(const char *);
extern int getpid(void);
extern void *opendir(const char *);
extern void *readdir(void *);
extern int closedir(void *);

typedef int (*disp_fn)(hook_ctx *);
typedef const trans_plugin_info *(*info_fn)(void);

typedef struct dirent_x {
  u64 ino; long off; unsigned short reclen; unsigned char type; char name[256];
} dirent_x;

#define DEFAULT_PLUGIN_DIR "/data/data/com.termux/files/usr/lib/bash/trans-plugins"
#define MAXP 32
/* 订阅表改为动态分配（见 load_all），这里只是扫描时的安全上限，
   用来防插件忘了写 0 结尾时跑到野内存。不会被它截断。 */
#define SUB_MAX 65536
#define CAP_MAX (256 * 1024)
#define HIGHFD 10
#define DEFER_MAX 8
#define TSTACK 32
#define DEFER_TEXT 96

#define BS __attribute__((section(".trans_bss")))

BS static void *g_h[MAXP];
BS static disp_fn g_d[MAXP];
BS static info_fn g_i[MAXP];
BS static u32 *g_sub[MAXP];
BS static int g_nsub[MAXP];
BS static int g_prio[MAXP];
BS static int g_n;
BS static int g_st;
BS static int g_verbose;
BS static u64 g_calls;
BS static u64 g_seq;
BS static char g_dir[300];
BS static char g_path[420];
BS static char g_envbuf[4096];

/* 捕获状态：一律靠 ensure_init 显式赋值（.trans_bss 无初始化器） */
#define CAPFD_NONE (-2)
BS static int g_capfd;
BS static int g_savefd;
BS static int g_nocap;
BS static char g_capbuf[CAP_MAX + 1];
BS static long g_caplen;

/* ABI 5 新增状态 */
BS static int g_depth;
BS static u64 g_tstack[TSTACK];
BS static int g_pid;
BS static int g_ppid;
BS static int g_uid;
BS static int g_gid;
BS static char g_cwd[300];
BS static char g_statusbuf[1024];
BS static char g_getenvbuf[512];

/* HOOK_DEFER 延迟队列 */
BS static u32 g_dq_id[DEFER_MAX];
BS static int g_dq_n;
BS static char g_dq_text[DEFER_MAX][DEFER_TEXT];

static void ensure_init(void);
void trans_cap_begin(void);
void trans_cap_end(void);

static void slog(const char *s)
{
  u64 n = 0;
  while (s[n]) n++;
  write(2, s, n);
}

/* ---------------------------------------------------------------- 环境 */
static long slurp_environ(char *buf, long cap)
{
  int fd = open("/proc/self/environ", 0);
  long n;
  if (fd < 0) return 0;
  n = read(fd, buf, (u64) (cap - 1));
  close(fd);
  if (n <= 0) return 0;
  buf[n] = 0;
  return n;
}

static int read_env(void)
{
  int fd;
  char *buf;
  long n, i;
  const char *key = "TRANS_PLUGINS_DIR=";
  const char *nokey = "TRANS_NO_CAP=1";

  fd = open("/proc/self/environ", 0);
  if (fd < 0) return 0;
  buf = g_envbuf;
  n = read(fd, buf, 4095);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = 0;

  i = 0;
  while (i < n) {
    if (strncmp(buf + i, nokey, 13) == 0) g_nocap = 1;
    if (strncmp(buf + i, key, 18) == 0) {
      const char *v = buf + i + 18;
      u64 j = 0;
      while (v[j] && j < 290) { g_dir[j] = v[j]; j++; }
      g_dir[j] = 0;
      return j > 0;
    }
    while (i < n && buf[i]) i++;
    i++;
  }
  return 0;
}

/* 从 environ 里取单个变量，写入 out（截断到 cap-1），返回长度 */
static u64 env_lookup(const char *key, char *out, u64 cap)
{
  long n, i;
  u64 kl = 0, j = 0;
  while (key[kl]) kl++;
  n = slurp_environ(g_envbuf, 4096);
  if (n <= 0) return 0;
  i = 0;
  while (i < n) {
    if (strncmp(g_envbuf + i, key, kl) == 0 && g_envbuf[i + kl] == '=') {
      const char *v = g_envbuf + i + kl + 1;
      while (v[j] && j < cap - 1) { out[j] = v[j]; j++; }
      out[j] = 0;
      return j;
    }
    while (i < n && g_envbuf[i]) i++;
    i++;
  }
  return 0;
}

/* 读 /proc/self/status 填 ppid/uid/gid */
static void read_status(void)
{
  int fd = open("/proc/self/status", 0);
  long n, i;
  if (fd < 0) return;
  n = read(fd, g_statusbuf, 1023);
  close(fd);
  if (n <= 0) return;
  g_statusbuf[n] = 0;
  i = 0;
  while (i < n) {
    if (strncmp(g_statusbuf + i, "PPid:", 5) == 0) {
      long v = 0, p = i + 5;
      while (g_statusbuf[p] == ' ' || g_statusbuf[p] == 9) p++;
      while (g_statusbuf[p] >= '0' && g_statusbuf[p] <= '9') { v = v * 10 + (g_statusbuf[p] - '0'); p++; }
      g_ppid = (int) v;
    }
    if (strncmp(g_statusbuf + i, "Uid:", 4) == 0) {
      long v = 0, p = i + 4;
      while (g_statusbuf[p] == ' ' || g_statusbuf[p] == 9) p++;
      while (g_statusbuf[p] >= '0' && g_statusbuf[p] <= '9') { v = v * 10 + (g_statusbuf[p] - '0'); p++; }
      g_uid = (int) v;
    }
    if (strncmp(g_statusbuf + i, "Gid:", 4) == 0) {
      long v = 0, p = i + 4;
      while (g_statusbuf[p] == ' ' || g_statusbuf[p] == 9) p++;
      while (g_statusbuf[p] >= '0' && g_statusbuf[p] <= '9') { v = v * 10 + (g_statusbuf[p] - '0'); p++; }
      g_gid = (int) v;
    }
    while (i < n && g_statusbuf[i] != 10) i++;
    i++;
  }
}

static void read_cwd(void)
{
  if (env_lookup("PWD", g_cwd, 300) == 0) g_cwd[0] = 0;
}

/* ---------------------------------------------------------------- 加载 */
static int is_subscribed(int idx, u32 id)
{
  int k;
  if (g_nsub[idx] <= 0) return 1;          /* 无订阅表 = 订阅全部 */
  for (k = 0; k < g_nsub[idx]; k++)
    if (g_sub[idx][k] == id) return 1;
  return 0;
}

static void sort_by_prio(void)
{
  int i, j, m;
  /* 插入排序：priority 小的先跑。
     订阅表已是指针（动态分配），排序时只交换指针，不再拷数组。 */
  for (i = 1; i < g_n; i++) {
    void *kh; disp_fn kd; info_fn ki; int kp, kn; u32 *ks;
    j = i - 1;
    if (j < 0 || g_prio[j] <= g_prio[i]) continue;
    kh = g_h[i]; kd = g_d[i]; ki = g_i[i];
    kp = g_prio[i]; kn = g_nsub[i]; ks = g_sub[i];
    while (j >= 0 && g_prio[j] > kp) j--;
    for (m = i; m > j + 1; m--) {
      g_h[m] = g_h[m - 1]; g_d[m] = g_d[m - 1]; g_i[m] = g_i[m - 1];
      g_prio[m] = g_prio[m - 1]; g_nsub[m] = g_nsub[m - 1];
      g_sub[m] = g_sub[m - 1];
    }
    g_h[j + 1] = kh; g_d[j + 1] = kd; g_i[j + 1] = ki;
    g_prio[j + 1] = kp; g_nsub[j + 1] = kn; g_sub[j + 1] = ks;
  }
}

static void load_all(void)
{
  void *d;
  int guard = 0;
  d = opendir(g_dir);
  if (!d) {
    if (g_verbose) slog("[trans] opendir fail\n");
    return;
  }
  for (;;) {
    dirent_x *e = (dirent_x *) readdir(d);
    const char *nm;
    u64 l, k, j;
    void *h;
    disp_fn f;
    info_fn inf;
    if (!e) break;
    if (++guard > 256) break;
    nm = e->name;
    if (nm[0] == 0 || nm[0] == 46) continue;
    if (e->type == 4) continue;              /* DT_DIR：跳过子目录 */
    l = strlen(nm);
    /* 后缀为 .disabled 的一律跳过（9 个字符），其余任何后缀/无后缀都尝试加载 */
    if (l >= 9) {
      const char *s = nm + l - 9;
      if (s[0]==46 && s[1]==100 && s[2]==105 && s[3]==115 && s[4]==97 &&
          s[5]==98 && s[6]==108 && s[7]==101 && s[8]==100) continue;   /* .disabled */
    }
    if (g_n >= MAXP) break;

    k = 0;
    while (g_dir[k] && k < 400) { g_path[k] = g_dir[k]; k++; }
    if (k > 0 && g_path[k - 1] != 47) { g_path[k] = 47; k++; }
    j = 0;
    while (nm[j] && k < 400) { g_path[k] = nm[j]; k++; j++; }
    g_path[k] = 0;

    h = dlopen(g_path, 2);
    if (!h) { slog("[trans] dlopen fail\n"); continue; }
    f = (disp_fn) dlsym(h, "trans_plugin_dispatch");
    if (!f) { slog("[trans] no dispatch\n"); continue; }

    /* 元数据是可选的：老插件没有 get_info，则订阅全部、priority=1000 */
    g_prio[g_n] = 1000;
    g_nsub[g_n] = 0;
    g_i[g_n] = 0;
    inf = (info_fn) dlsym(h, "trans_plugin_get_info");
    if (inf) {
      const trans_plugin_info *pi = inf();
      if (pi) {
        g_i[g_n] = inf;
        if (pi->priority != 0) g_prio[g_n] = pi->priority;
        if (pi->subscribes) {
          int c = 0;
          while (c < SUB_MAX && pi->subscribes[c] != 0) c++;
          if (c > 0) {
            u32 *arr = (u32 *) malloc((u64) (c + 1) * 4);
            if (arr) {
              int t;
              for (t = 0; t < c; t++) arr[t] = pi->subscribes[t];
              arr[c] = 0;
              g_sub[g_n] = arr;
              g_nsub[g_n] = c;
            }
          }
        }
      }
    }
    g_h[g_n] = h;
    g_d[g_n] = f;
    g_n++;
    slog("[trans] plugin loaded\n");
  }
  closedir(d);
  sort_by_prio();
}

static void ensure_init(void)
{
  if (g_st != 0) return;
  g_st = 2;
  /* ---- 所有 .trans_bss 静态状态必须在这里显式赋值 ---- */
  g_capfd = CAPFD_NONE;
  g_savefd = -1;
  g_caplen = 0;
  g_nocap = 0;
  g_n = 0;
  g_calls = 0;
  g_seq = 0;
  g_depth = 0;
  g_dq_n = 0;
  g_pid = getpid();
  g_ppid = -1;
  g_uid = -1;
  g_gid = -1;
  g_cwd[0] = 0;
  g_capbuf[0] = 0;
  {
    int z;
    for (z = 0; z < TSTACK; z++) g_tstack[z] = 0;
    for (z = 0; z < MAXP; z++) { g_nsub[z] = 0; g_prio[z] = 1000; g_i[z] = 0; g_sub[z] = 0; }
  }
  read_status();
  read_cwd();
  g_verbose = read_env();
  if (!g_verbose) {
    const char *d = DEFAULT_PLUGIN_DIR;
    u64 i = 0;
    while (d[i] && i < 290) { g_dir[i] = d[i]; i++; }
    g_dir[i] = 0;
  }
  if (g_dir[0]) load_all();
  g_st = 1;
}

/* ---------------------------------------------------------------- 派发 */
static void fill_env_fields(ctx_generic *g)
{
  g->pid = g_pid;
  g->ppid = g_ppid;
  g->uid = g_uid;
  g->gid = g_gid;
  g->cwd = g_cwd;
  g->seq = ++g_seq;
  g->depth = g_depth;
  g->self = (void *) g;
  g->base.opaque = (void *) g;
}

static void trans_generic_init(ctx_generic *g, u32 id, const char *text, long value)
{
  memset(g, 0, sizeof(ctx_generic));
  g->base.hook_id = id;
  g->base.abi_version = TRANS_PLUGIN_ABI_VERSION;
  g->text = text;
  if (text) g->text_len = strlen(text);
  g->value = value;
  fill_env_fields(g);
}

/* 延迟队列：登记一次 DEFER */
static void defer_push(u32 id, const char *text)
{
  int i;
  u64 j = 0;
  if (g_dq_n >= DEFER_MAX) return;
  for (i = 0; i < g_dq_n; i++) if (g_dq_id[i] == id) return;  /* 已有同类挂起 */
  g_dq_id[g_dq_n] = id;
  if (text) { while (text[j] && j < DEFER_TEXT - 1) { g_dq_text[g_dq_n][j] = text[j]; j++; } }
  g_dq_text[g_dq_n][j] = 0;
  g_dq_n++;
}

static int dispatch_one(ctx_generic *g, u32 id)
{
  int r = 0;
  int i;
  int any = 0;
  for (i = 0; i < g_n; i++) {
    int a;
    if (!is_subscribed(i, id)) continue;
    any = 1;
    a = g_d[i]((hook_ctx *) g);
    if (a == HOOK_REPLACE || a == HOOK_CANCEL || a == HOOK_VETO) { r = a; break; }
    if (a == HOOK_DEFER) { defer_push(id, g->text); continue; }
    if (a == HOOK_MODIFIED) r = 1;
    if (g->base.interrupted) { r = 1; break; }
  }
  return any ? r : 0;
}

static int trans_dispatch_generic(ctx_generic *g)
{
  int r;
  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();
  if (g_n <= 0) return 0;
  g_calls++;
  g->t_in_ns = g_calls;
  r = dispatch_one(g, g->base.hook_id);
  return r;
}

/* 把延迟队列里的挂起重放一次（在提示符阶段调用） */
static void defer_flush(void)
{
  int i, n;
  if (g_dq_n <= 0) return;
  n = g_dq_n;
  g_dq_n = 0;
  for (i = 0; i < n; i++) {
    ctx_generic g;
    trans_generic_init(&g, g_dq_id[i], g_dq_text[i], 0);
    dispatch_one(&g, g_dq_id[i]);
    if (g.out_text) free(g.out_text);
  }
}

/* ---------------------------------------------------------------- 时间栈 */
static void tpush(void)
{
  if (g_depth < TSTACK) g_tstack[g_depth] = g_calls;
  if (g_depth < 1 << 24) g_depth++;
}

static void tpop(void)
{
  if (g_depth > 0) g_depth--;
}

/* ---------------------------------------------------------------- hooks */
__attribute__((visibility("default")))
void trans_h_void(u32 id, const char *text, long value)
{
  ctx_generic g;
  if (id == HOOK_CAP_BEGIN) { trans_cap_begin(); return; }
  if (id == HOOK_CAP_END) { trans_cap_end(); return; }
  if (g_st == 2) return;
  if (g_st == 0) ensure_init();
  /* fork 前必须先结束捕获。捕获把 fd1 换成 /dev/pts/N（自建的 pty），
     fork 出来的子进程会原样继承这个 fd1；子进程若比父进程活得久
     （交互 shell、长时间命令），它的全部输出只写进父进程的捕获 pty，
     而父进程阻塞在 wait 上永远到不了 CAP_END，输出就凭空消失。
     在 make_child 入口先把捕获收尾、fd1 还原，子进程拿到的就是真终端。 */
  if (id == HOOK_CMD_FORK_PRE && g_capfd != CAPFD_NONE) trans_cap_end();
  if (id == HOOK_PROMPT_TEXT && g_dq_n > 0) defer_flush();
  tpush();
  trans_generic_init(&g, id, text, value);
  trans_dispatch_generic(&g);
  if (g.out_text) free(g.out_text);
  tpop();
}

__attribute__((visibility("default")))
int trans_h_int(u32 id, const char *text, long value, int *io)
{
  ctx_generic g;
  long ov = io ? (long) *io : value;
  int r;
  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();
  tpush();
  trans_generic_init(&g, id, text, value);
  g.rv_in = io ? *io : 0;
  g.out_value = &ov;
  r = trans_dispatch_generic(&g);
  g.rv_out = (int) ov;
  if (io && ov != (long) *io) *io = (int) ov;
  if (g.out_text) free(g.out_text);
  tpop();
  return r;
}

__attribute__((visibility("default")))
long trans_h_long(u32 id, const char *text, long value)
{
  ctx_generic g;
  long ov = value;
  if (g_st == 2) return value;
  if (g_st == 0) ensure_init();
  tpush();
  trans_generic_init(&g, id, text, value);
  g.rv_in = (int) value;
  g.out_value = &ov;
  trans_dispatch_generic(&g);
  g.rv_out = (int) ov;
  tpop();
  return ov;
}

__attribute__((visibility("default")))
char *trans_h_text(u32 id, const char *text, long value)
{
  ctx_generic g;
  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();
  tpush();
  trans_generic_init(&g, id, text, value);
  trans_dispatch_generic(&g);
  tpop();
  if (g.out_text && g.out_text != text) return strdup(g.out_text);
  if (g.out_text) free(g.out_text);
  return 0;
}

__attribute__((visibility("default")))
void trans_h_multi(const unsigned int *ids, const char *const *labels, int n)
{
  ctx_generic g;
  int i;
  if (g_st == 2 || !ids) return;
  if (g_st == 0) ensure_init();
  tpush();
  for (i = 0; i < n; i++) {
    trans_generic_init(&g, ids[i], labels ? labels[i] : 0, 0);
    trans_dispatch_generic(&g);
    if (g.out_text) free(g.out_text);
  }
  tpop();
}

__attribute__((visibility("default")))
char *trans_h_ret_text(u32 id, const char *label, char *old)
{
  ctx_generic g;
  char *n;
  if (g_st == 2) return old;
  if (g_st == 0) ensure_init();
  tpush();
  trans_generic_init(&g, id, label, 0);
  g.ptr = old;
  g.out_ptr = old;
  /* 提示符阶段：把上一条命令捕获到的输出接到插件 ctx 上 */
  if (id == HOOK_PROMPT_TEXT && g_caplen > 0) {
    g.text = g_capbuf;
    g.text_len = (u64) g_caplen;
    g.buf = g_capbuf;
    g.buf_len = (u64) g_caplen;
  }
  trans_dispatch_generic(&g);
  n = (g.out_text && g.out_text != old) ? strdup(g.out_text) : 0;
  if (!n && g.out_ptr && g.out_ptr != old) n = strdup((const char *) g.out_ptr);
  tpop();
  if (n) {
    if (old) free(old);
    return n;
  }
  if (g.out_text) free(g.out_text);
  return old;
}

/* 链式短路：按顺序派发多个 id，遇到 REPLACE/CANCEL/VETO 立即停 */
__attribute__((visibility("default")))
int trans_h_chain(const unsigned int *ids, const char *text, int n)
{
  ctx_generic g;
  int i, r = 0;
  if (g_st == 2 || !ids) return 0;
  if (g_st == 0) ensure_init();
  tpush();
  for (i = 0; i < n; i++) {
    trans_generic_init(&g, ids[i], text, 0);
    r = trans_dispatch_generic(&g);
    if (g.out_text) free(g.out_text);
    if (r == HOOK_REPLACE || r == HOOK_CANCEL || r == HOOK_VETO) break;
  }
  tpop();
  return r;
}

/* 条件派发：cond 非 0 才派发 */
__attribute__((visibility("default")))
int trans_h_cond(u32 id, const char *text, long value, int cond)
{
  if (!cond) return 0;
  return trans_h_int(id, text, value, 0);
}

/* 专用：标准流（ctx_stream） */
__attribute__((visibility("default")))
int trans_h_stream(u32 id, int fd, const char *buf, u64 len, const char *cmd)
{
  ctx_stream s;
  int r;
  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();
  if (g_n <= 0) return 0;
  memset(&s, 0, sizeof(s));
  s.base.hook_id = id;
  s.base.abi_version = TRANS_PLUGIN_ABI_VERSION;
  s.base.opaque = (void *) &s;
  s.fd = fd; s.buf = buf; s.len = len; s.cmd = cmd;
  g_calls++;
  tpush();
  r = dispatch_one((ctx_generic *) &s, id);
  tpop();
  return r;
}

/* 专用：内建（ctx_builtin） */
__attribute__((visibility("default")))
int trans_h_builtin(u32 id, const char *name, int argc, char **argv, int *ret)
{
  ctx_builtin b;
  int r;
  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();
  if (g_n <= 0) return 0;
  memset(&b, 0, sizeof(b));
  b.base.hook_id = id;
  b.base.abi_version = TRANS_PLUGIN_ABI_VERSION;
  b.base.opaque = (void *) &b;
  b.name = name; b.argc = argc; b.argv = argv;
  b.ret = ret ? *ret : 0;
  g_calls++;
  tpush();
  r = dispatch_one((ctx_generic *) &b, id);
  tpop();
  if (ret && b.ret != *ret) *ret = b.ret;
  return r;
}

/* 专用：结果（ctx_result） */
__attribute__((visibility("default")))
int trans_h_result(const char *cmd, int *exit_code, const char **out, u64 out_len,
                   const char **err, u64 err_len)
{
  ctx_result rs;
  int r;
  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();
  if (g_n <= 0) return 0;
  memset(&rs, 0, sizeof(rs));
  rs.base.hook_id = HOOK_RESULT_REPLACE;
  rs.base.abi_version = TRANS_PLUGIN_ABI_VERSION;
  rs.base.opaque = (void *) &rs;
  rs.cmd = cmd;
  rs.exit_code = exit_code ? *exit_code : 0;
  rs.out = out ? *out : 0; rs.out_len = out_len;
  rs.err = err ? *err : 0; rs.err_len = err_len;
  g_calls++;
  tpush();
  r = dispatch_one((ctx_generic *) &rs, HOOK_RESULT_REPLACE);
  tpop();
  if (exit_code && rs.exit_code != *exit_code) *exit_code = rs.exit_code;
  if (out && rs.out != *out) *out = rs.out;
  if (err && rs.err != *err) *err = rs.err;
  return r;
}

/* 专用：exec 全链路（ctx_exec） */
__attribute__((visibility("default")))
int trans_h_exec(ctx_exec *ex)
{
  static const u32 chain[5] = {
    HOOK_EXEC_PATH_OVERRIDE, HOOK_EXEC_ARGV_REWRITE, HOOK_EXEC_DLINK_ENV,
    HOOK_EXEC_ENVP_BUILD, HOOK_EXEC_PRE
  };
  int i, r = 0;
  if (!ex) return 0;
  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();
  if (g_n <= 0) return 0;
  ex->base.abi_version = TRANS_PLUGIN_ABI_VERSION;
  ex->base.opaque = (void *) ex;
  g_calls++;
  tpush();
  for (i = 0; i < 5; i++) {
    ex->base.hook_id = chain[i];
    r = dispatch_one((ctx_generic *) ex, chain[i]);
    if (r == HOOK_REPLACE || r == HOOK_CANCEL || r == HOOK_VETO) break;
  }
  tpop();
  return r;
}

/* ---------------------------------------------------------------- 核心导出 */
__attribute__((visibility("default")))
const char *trans_core_getenv(const char *name)
{
  if (!name) return 0;
  if (g_st == 0) ensure_init();
  if (env_lookup(name, g_getenvbuf, 512) == 0) return 0;
  return g_getenvbuf;
}

__attribute__((visibility("default")))
void trans_core_log(const char *msg)
{
  if (msg) slog(msg);
}

__attribute__((visibility("default")))
int trans_core_defer(u32 hook_id, hook_ctx *ctx)
{
  ctx_generic *g = (ctx_generic *) ctx;
  if (g_st == 0) ensure_init();
  defer_push(hook_id, g ? g->text : 0);
  return 0;
}

/* ---------------------------------------------------------------- 捕获
 * 核心约束：绝不碰 fd 0/1/2 的所有权。
 */

void trans_cap_begin(void)
{
  int mfd, sfd, savefd;
  unsigned int ptno = 0;
  struct winsize_x ws;
  char ptnbuf[64];
  struct termios_x tio;
  const char *pre;
  unsigned int v;
  int j2, t2;
  char tmp[12];

  if (g_st == 2) return;
  if (g_st == 0) ensure_init();
  if (g_capfd != CAPFD_NONE) return;
  if (g_nocap) return;
  g_caplen = 0;
  g_capbuf[0] = 0;

  /* fd 1 不是终端就没有捕获的意义 */
  if (ioctl(1, TIOCGWINSZ_X, &ws) != 0) return;

  mfd = open("/dev/ptmx", 0x802, 0);
  if (mfd < 0) { g_nocap = 1; return; }
  if (ioctl(mfd, TIOCSPTLCK_X, &ptno) < 0) { close(mfd); g_nocap = 1; return; }
  if (ioctl(mfd, TIOCGPTN_X, &ptno) < 0) { close(mfd); g_nocap = 1; return; }

  pre = "/dev/pts/";
  j2 = 0;
  while (pre[j2]) { ptnbuf[j2] = pre[j2]; j2++; }
  v = ptno;
  t2 = 0;
  if (v == 0) tmp[t2++] = '0';
  while (v > 0) { tmp[t2++] = (char)('0' + (v % 10)); v /= 10; }
  while (t2 > 0) ptnbuf[j2++] = tmp[--t2];
  ptnbuf[j2] = 0;

  sfd = open(ptnbuf, 0x802, 0);
  if (sfd < 0) { close(mfd); g_nocap = 1; return; }

  ioctl(sfd, TIOCSWINSZ_X, &ws);

  if (ioctl(sfd, TCGETS_X, &tio) == 0) {
    tio.c_iflag = 0;
    tio.c_oflag = 0;
    tio.c_lflag = 0;
    ioctl(sfd, TCSETS_X, &tio);
  }

  savefd = dup(1);
  if (savefd < 0) { close(sfd); close(mfd); g_nocap = 1; return; }
  if (dup2(sfd, 1) < 0) { close(savefd); close(sfd); close(mfd); g_nocap = 1; return; }
  close(sfd);

  fflush((void *) 0);
  fcntl(mfd, 4, 0x800L);

  g_capfd = mfd;
  g_savefd = savefd;
  g_caplen = 0;
}

void trans_cap_end(void)
{
  long total = 0;
  long n;
  long off;

  if (g_st == 2) return;
  if (g_st == 0) ensure_init();
  if (g_capfd == CAPFD_NONE) return;

  fflush((void *) 0);

  if (g_savefd >= 0) {
    dup2(g_savefd, 1);
    close(g_savefd);
    g_savefd = -1;
  }

  while (total < CAP_MAX) {
    n = read(g_capfd, g_capbuf + total, (u64)(CAP_MAX - total));
    if (n <= 0) break;
    total += n;
  }
  g_caplen = total;
  g_capbuf[total] = 0;
  close(g_capfd);
  g_capfd = CAPFD_NONE;

  off = 0;
  while (off < total) {
    n = write(1, g_capbuf + off, (u64)(total - off));
    if (n <= 0) break;
    off += n;
  }

  if (total > 0) {
    ctx_generic g;
    trans_generic_init(&g, HOOK_CMD_POST_EXEC, 0, 0);
    g.text = g_capbuf;
    g.text_len = (u64) g_caplen;
    g.buf = g_capbuf;
    g.buf_len = (u64) g_caplen;
    trans_dispatch_generic(&g);
    if (g.out_text) free(g.out_text);
  }
}

const char *trans_cap_get(long *len)
{
  if (len) *len = g_caplen;
  return g_capbuf;
}

void trans_cap_clear(void)
{
  g_caplen = 0;
  g_capbuf[0] = 0;
}

/* 供 bash 侧读取当前 ctx 快照（不在插件链上时用） */
__attribute__((visibility("default")))
void trans_core_snapshot(ctx_generic *out)
{
  if (!out) return;
  if (g_st == 0) ensure_init();
  memset(out, 0, sizeof(ctx_generic));
  out->base.abi_version = TRANS_PLUGIN_ABI_VERSION;
  fill_env_fields(out);
}

/* ---------------------------------------------------------------- 主入口 */
__attribute__((visibility("default")))
int trans_h_full(u32 id, const char *label, long value, char **out_text, long *io, int *flag)
{
  ctx_generic g;
  long ov = io ? *io : value;
  int r;

  if (g_st == 2) return 0;
  if (g_st == 0) ensure_init();

  tpush();
  trans_generic_init(&g, id, label, value);
  g.out_text = 0;
  g.rv_in = io ? (int) *io : 0;
  g.out_value = &ov;
  g.out_flag = flag;
  g.stage = 0;

  if (id == HOOK_CAP_END) {
    long n2 = 0;
    const char *cp = trans_cap_get(&n2);
    if (n2 > 0) {
      g.text = cp;
      g.text_len = (u64) n2;
      g.buf = cp;
      g.buf_len = (u64) n2;
    }
  }
  /* 插件在 PROMPT_TEXT 阶段读“上一条命令的输出”做后处理。
     把捕获到的字节接到这个 hook 的 ctx 上。 */
  if (id == HOOK_PROMPT_TEXT && g_caplen > 0) {
    g.text = g_capbuf;
    g.text_len = (u64) g_caplen;
    g.buf = g_capbuf;
    g.buf_len = (u64) g_caplen;
  }

  r = trans_dispatch_generic(&g);
  g.rv_out = (int) ov;
  g.stage = 1;
  if (g.out_text) {
    if (out_text) *out_text = g.out_text;
    else free(g.out_text);
  }
  if (io && ov != *io) *io = ov;
  tpop();
  return r;
}
