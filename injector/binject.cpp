// ============================================================================
//  binject —— AArch64 ELF 追加式注入器（C++17 单文件实现）
//
//  用途：把一个位置无关的目标文件（.o）的 .text / 只读 section 追加到宿主
//        ELF 的尾部，并为每个插桩站点生成跳板（thunk），把站点处的原始
//        指令改写为 `b <thunk>`。
//
//  设计要点：
//    1. 追加式注入：不改动宿主任何已有内容，只在文件尾部新增可加载段，
//       并新增/改写 program header（PT_LOAD / PT_PHDR）。
//    2. 手写重定位：只处理 AArch64 上真正会出现在 PIC 代码里的那几种
//       （ADR_PREL_PG_HI21 / ADD_ABS_LO12_NC / ADR_PREL_LO21 /
//        LDST*_ABS_LO12_NC / CALL26 / JUMP26），其余一律报错终止，
//       绝不放任一个"指向没搬过去的字节"的重定位进入产物。
//    3. 落盘前强制校验：被重定位引用的每个 section 都必须已经安排好 VA，
//       否则直接失败；.bss(NOBITS) 被引用同样直接失败。
//
//  与 tramp3.py 的关系：本文件把 thunk 生成逻辑内联，指令编码逐位对齐，
//  保证生成产物与旧工具链字节完全一致。
// ============================================================================

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>
#include <stdexcept>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t  i64;

// ---------------------------------------------------------------- 错误处理
[[noreturn]] static void die(const std::string &msg) {
    std::fprintf(stderr, "FATAL: %s\n", msg.c_str());
    std::exit(1);
}

// ============================================================================
//  极简 JSON 解析器
//  只需要覆盖本项目输入文件的形态：object / array / string / number /
//  true / false / null。number 一律解析为 double 后再按需取整，
//  与 Python 的 json.load 在 <2^53 范围内求值一致。
// ============================================================================
struct JVal;
typedef std::vector<JVal> JArr;
typedef std::vector<std::pair<std::string, JVal> > JObj;   // 保序，便于调试

struct JVal {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } t;
    bool b;
    double num;
    std::string s;
    JArr arr;
    JObj obj;

    JVal() : t(NUL), b(false), num(0) {}

    bool isNum() const { return t == NUM; }
    bool isStr() const { return t == STR; }
    bool isArr() const { return t == ARR; }
    bool isObj() const { return t == OBJ; }

    // 按 key 取 object 成员；找不到返回 nullptr
    const JVal *get(const std::string &k) const {
        for (size_t i = 0; i < obj.size(); i++)
            if (obj[i].first == k) return &obj[i].second;
        return nullptr;
    }
};

struct JParser {
    const char *p;
    const char *end;
    const char *begin;

    JParser(const std::string &text) {
        begin = text.data();
        p = text.data();
        end = text.data() + text.size();
    }

    [[noreturn]] void fail(const std::string &why) {
        size_t at = (size_t)(p - begin);
        char buf[128];
        std::snprintf(buf, sizeof buf, "JSON 解析失败于偏移 %zu: ", at);
        die(std::string(buf) + why);
        std::exit(1);   // 不可达，仅为消除 noreturn 返回值警告
    }

    void skipWs() {
        while (p < end) {
            char c = *p;
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p++;
            else break;
        }
    }

    char peek() { skipWs(); return p < end ? *p : '\0'; }

    void expect(char c) {
        skipWs();
        if (p >= end || *p != c) {
            char buf[64];
            std::snprintf(buf, sizeof buf, "期望字符 '%c'", c);
            fail(buf);
        }
        p++;
    }

    // ---- 字符串 ----
    std::string parseString() {
        expect('"');
        std::string out;
        while (p < end) {
            unsigned char c = (unsigned char)*p++;
            if (c == '"') return out;
            if (c == '\\') {
                if (p >= end) fail("字符串转义越界");
                char e = *p++;
                switch (e) {
                    case '"':  out.push_back('"');  break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/');  break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        if (end - p < 4) fail("\\u 转义不足 4 位");
                        unsigned cp = 0;
                        for (int i = 0; i < 4; i++) {
                            char h = *p++;
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                            else fail("\\u 转义含非十六进制字符");
                        }
                        // 本项目数据全为 ASCII，超出范围的按 UTF-8 编码
                        if (cp < 0x80) out.push_back((char)cp);
                        else if (cp < 0x800) {
                            out.push_back((char)(0xC0 | (cp >> 6)));
                            out.push_back((char)(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back((char)(0xE0 | (cp >> 12)));
                            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back((char)(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: fail("未知的字符串转义");
                }
            } else {
                out.push_back((char)c);
            }
        }
        fail("字符串未闭合");
    }

    // ---- 数字 ----
    double parseNumber() {
        skipWs();
        const char *s = p;
        if (p < end && (*p == '-' || *p == '+')) p++;
        bool any = false;
        while (p < end && *p >= '0' && *p <= '9') { p++; any = true; }
        if (p < end && *p == '.') {
            p++;
            while (p < end && *p >= '0' && *p <= '9') { p++; any = true; }
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            p++;
            if (p < end && (*p == '-' || *p == '+')) p++;
            while (p < end && *p >= '0' && *p <= '9') p++;
        }
        if (!any) fail("数字字面量非法");
        std::string lit(s, (size_t)(p - s));
        return std::strtod(lit.c_str(), nullptr);
    }

    JVal parseValue() {
        skipWs();
        JVal v;
        if (p >= end) fail("意外的输入结束");
        char c = *p;
        if (c == '{') {
            v.t = JVal::OBJ;
            p++;
            if (peek() == '}') { p++; return v; }
            for (;;) {
                std::string k = parseString();
                expect(':');
                JVal vv = parseValue();
                v.obj.push_back(std::make_pair(k, vv));
                char d = peek();
                if (d == ',') { p++; continue; }
                if (d == '}') { p++; break; }
                fail("对象成员后应为 ',' 或 '}'");
            }
        } else if (c == '[') {
            v.t = JVal::ARR;
            p++;
            if (peek() == ']') { p++; return v; }
            for (;;) {
                v.arr.push_back(parseValue());
                char d = peek();
                if (d == ',') { p++; continue; }
                if (d == ']') { p++; break; }
                fail("数组元素后应为 ',' 或 ']'");
            }
        } else if (c == '"') {
            v.t = JVal::STR;
            v.s = parseString();
        } else if (c == 't') {
            if (end - p < 4 || std::strncmp(p, "true", 4) != 0) fail("非法字面量");
            p += 4; v.t = JVal::BOOL; v.b = true;
        } else if (c == 'f') {
            if (end - p < 5 || std::strncmp(p, "false", 5) != 0) fail("非法字面量");
            p += 5; v.t = JVal::BOOL; v.b = false;
        } else if (c == 'n') {
            if (end - p < 4 || std::strncmp(p, "null", 4) != 0) fail("非法字面量");
            p += 4; v.t = JVal::NUL;
        } else {
            v.t = JVal::NUM;
            v.num = parseNumber();
        }
        return v;
    }

    JVal parse() {
        JVal v = parseValue();
        skipWs();
        if (p != end) {
            // Python 的 json.load 遇到尾部多余内容会报错，这里保持一致
            fail("文档结束后仍有内容");
        }
        return v;
    }
};

static std::string readAll(const std::string &path) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) die("无法打开文件: " + path);
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n < 0) die("无法获取文件大小: " + path);
    std::string buf;
    buf.resize((size_t)n);
    if (n > 0 && std::fread(&buf[0], 1, (size_t)n, f) != (size_t)n)
        die("读取文件失败: " + path);
    std::fclose(f);
    return buf;
}

static JVal loadJson(const std::string &path) {
    std::string t = readAll(path);
    JParser ps(t);
    return ps.parse();
}

// ============================================================================
//  AArch64 指令编码原语
//  每个插桩站点把原始指令替换成 `b <thunk>`（4 字节，可达 ±128MB）。
//  thunk 负责：
//    1. 保存 x29/x30 与 x0..x15（AAPCS 调用者可见的被改写寄存器）
//    2. 依次调用注册的 hook 函数 (id, label, 0)
//    3. 恢复寄存器
//    4. 按原指令语义把控制权交还宿主
// ============================================================================
static const u32 FRAME = 0x90;
static const int PAIRS[8][3] = {
    {0, 1, 16}, {2, 3, 32}, {4, 5, 48}, {6, 7, 64},
    {8, 9, 80}, {10, 11, 96}, {12, 13, 112}, {14, 15, 128}
};

static i64 sext(i64 v, int bits) {
    i64 m = (i64)1 << (bits - 1);
    v &= ((i64)1 << bits) - 1;
    return (v ^ m) - m;
}

static u32 stp_pre(u32 rt, u32 rt2, u32 rn, i64 imm) {
    return 0xA9800000u | (((u32)(imm >> 3) & 0x7Fu) << 15) | (rt2 << 10) | (rn << 5) | rt;
}
static u32 stp_off(u32 rt, u32 rt2, u32 rn, i64 imm) {
    return 0xA9000000u | (((u32)(imm >> 3) & 0x7Fu) << 15) | (rt2 << 10) | (rn << 5) | rt;
}
static u32 ldp_off(u32 rt, u32 rt2, u32 rn, i64 imm) {
    return 0xA9400000u | (((u32)(imm >> 3) & 0x7Fu) << 15) | (rt2 << 10) | (rn << 5) | rt;
}
static u32 ldp_post(u32 rt, u32 rt2, u32 rn, i64 imm) {
    return 0xA8C00000u | (((u32)(imm >> 3) & 0x7Fu) << 15) | (rt2 << 10) | (rn << 5) | rt;
}
static u32 movz(u32 rd, u32 imm16) {
    return 0x52800000u | ((imm16 & 0xFFFFu) << 5) | rd;
}
static u32 movk(u32 rd, u32 imm16, u32 shift) {
    return 0x72800000u | ((shift / 16) << 21) | ((imm16 & 0xFFFFu) << 5) | rd;
}
static u32 bl(u64 off) {
    return 0x94000000u | ((u32)(off >> 2) & 0x3FFFFFFu);
}
static u32 b_(u64 off) {
    return 0x14000000u | ((u32)(off >> 2) & 0x3FFFFFFu);
}
static u32 adrp(u32 rd, u64 page_delta) {
    return 0x90000000u | (((u32)(page_delta >> 12) & 3u) << 29) |
           (((u32)(page_delta >> 14) & 0x7FFFFu) << 5) | rd;
}
static u32 add_lo12(u32 rd, u32 rn, u64 target) {
    return 0x91000000u | (((u32)target & 0xFFFu) << 10) | (rn << 5) | rd;
}

// ---------------------------------------------------------------- 跳转类型判定
static const char *branch_kind(u32 insn) {
    if (insn == 0xD65F03C0u) return "ret";
    u32 op = insn >> 26;
    if (op == 0x25) return "bl";
    if (op == 0x5)  return "b";
    if (op == 0x34 || op == 0x35) return "cbz";
    if (op == 0x36 || op == 0x37) return "tbz";
    if (op == 0x15) return "bcond";
    return "plain";
}

static u64 branch_target(u32 insn, u64 pc) {
    i64 i26 = sext((i64)(insn & 0x3FFFFFFu), 26);
    return (u64)((i64)pc + (i26 << 2));
}

static u64 reg_branch_target(u32 insn, u64 pc) {
    i64 imm;
    if ((insn >> 24) == 0x36 || (insn >> 24) == 0x37)   // tbz / tbnz
        imm = sext((i64)(((insn >> 5) & 0x3FFFu) << 2), 16);
    else                                                 // cbz / cbnz
        imm = sext((i64)(((insn >> 5) & 0x7FFFFu) << 2), 21);
    return (u64)((i64)pc + imm);
}

static u32 retarget_reg_branch(u32 insn, u64 new_pc, u64 orig_pc) {
    u64 tgt = reg_branch_target(insn, orig_pc);
    i64 delta = (i64)tgt - (i64)new_pc;
    if ((insn >> 24) == 0x36 || (insn >> 24) == 0x37) {
        i64 d = delta >> 2;
        if (d < -((i64)1 << 13) || d >= ((i64)1 << 13))
            die("tbz/tbnz 重定向超出范围");
        return (insn & ~(0x3FFFu << 5)) | (((u32)d & 0x3FFFu) << 5);
    }
    i64 d = delta >> 2;
    if (d < -((i64)1 << 18) || d >= ((i64)1 << 18))
        die("cbz/cbnz 重定向超出范围");
    return (insn & ~(0x7FFFFu << 5)) | (((u32)d & 0x7FFFFu) << 5);
}

static u32 retarget_bcond(u32 insn, u64 new_pc, u64 orig_pc) {
    i64 imm = sext((i64)((insn >> 5) & 0x7FFFFu), 19) << 2;
    u64 tgt = (u64)((i64)orig_pc + imm);
    i64 d = ((i64)tgt - (i64)new_pc) >> 2;
    if (d < -((i64)1 << 18) || d >= ((i64)1 << 18))
        die("b.cond 重定向超出范围");
    return (insn & ~(0x7FFFFu << 5)) | (((u32)d & 0x7FFFFu) << 5);
}

// ---------------------------------------------------------------- 主体构造
typedef std::vector<u32> Words;
// hook id 是 32 位（0xGGNNNN），单条 movz 只能装 16 位；高位非零时
// 补一条 movk 装高 16 位。高位为零时仍只发一条，保证旧 id（<=0xFFFF）
// 的产物与之前逐字节一致。
static void emit_mov_id(Words &w, u32 rd, u32 id) {
    w.push_back(movz(rd, id & 0xFFFFu));
    if (id >> 16) w.push_back(movk(rd, (id >> 16) & 0xFFFFu, 16));
}

static void emit_save(Words &w) {
    w.push_back(stp_pre(29, 30, 31, -(i64)FRAME));
    for (int i = 0; i < 8; i++)
        w.push_back(stp_off((u32)PAIRS[i][0], (u32)PAIRS[i][1], 31, PAIRS[i][2]));
}
static void emit_restore(Words &w) {
    for (int i = 0; i < 8; i++)
        w.push_back(ldp_off((u32)PAIRS[i][0], (u32)PAIRS[i][1], 31, PAIRS[i][2]));
    w.push_back(ldp_post(29, 30, 31, (i64)FRAME));
}

// alias 是 [(hid, label_va), ...] 的附加断言
static void emit_hooks(Words &w, u64 thunk_va, u32 hid, u64 label_va,
                       u64 target_va, const std::vector<std::pair<u32, u64> > &alias) {
    std::vector<std::pair<u32, u64> > ids;
    ids.push_back(std::make_pair(hid, label_va));
    for (size_t i = 0; i < alias.size(); i++) ids.push_back(alias[i]);
    for (size_t i = 0; i < ids.size(); i++) {
        u32 aid = ids[i].first;
        u64 alab = ids[i].second;
        emit_mov_id(w, 0, aid);
        u64 iv = thunk_va + 4 * (u64)w.size();
        w.push_back(adrp(1, (alab & ~(u64)0xFFF) - (iv & ~(u64)0xFFF)));
        w.push_back(add_lo12(1, 1, alab));
        w.push_back(movz(2, 0));
        w.push_back(bl(target_va - (thunk_va + 4 * (u64)w.size())));
    }
}

static Words thunk_head(u32 hid, u64 thunk_va, u64 label_va, u64 target_va,
                        const std::vector<std::pair<u32, u64> > &alias) {
    Words w;
    emit_save(w);
    emit_hooks(w, thunk_va, hid, label_va, target_va, alias);
    emit_restore(w);
    return w;
}

// 函数中部插桩：按原指令类型正确交还控制权
static Words build_mid(u32 hid, u64 thunk_va, u64 label_va, u64 target_va,
                       u32 orig_insn, u64 resume_va, u64 orig_pc,
                       const std::vector<std::pair<u32, u64> > &alias) {
    Words w = thunk_head(hid, thunk_va, label_va, target_va, alias);
    std::string kind = branch_kind(orig_insn);
    if (kind == "bl") {
        u64 tgt = branch_target(orig_insn, orig_pc);
        w.push_back(bl(tgt - (thunk_va + 4 * (u64)w.size())));
        w.push_back(b_(resume_va - (thunk_va + 4 * (u64)w.size())));
        return w;
    }
    if (kind == "b") {
        u64 tgt = branch_target(orig_insn, orig_pc);
        w.push_back(b_(tgt - (thunk_va + 4 * (u64)w.size())));
        return w;
    }
    if (kind == "bcond") {
        u64 iv = thunk_va + 4 * (u64)w.size();
        w.push_back(retarget_bcond(orig_insn, iv, orig_pc));
        w.push_back(b_(resume_va - (thunk_va + 4 * (u64)w.size())));
        return w;
    }
    if (kind == "cbz" || kind == "tbz") {
        u64 iv = thunk_va + 4 * (u64)w.size();
        w.push_back(retarget_reg_branch(orig_insn, iv, orig_pc));
        w.push_back(b_(resume_va - (thunk_va + 4 * (u64)w.size())));
        return w;
    }
    // plain / ret：重放原指令，再返回（ret 之后那条 b 永远不会执行）
    w.push_back(orig_insn);
    if (kind != "ret")
        w.push_back(b_(resume_va - (thunk_va + 4 * (u64)w.size())));
    return w;
}

// 在 `ret` 处插桩：x0 是返回值，交给 trans_h_ret_text 允许插件改写。
// 只用 x0，32 字节栈帧足够。原 ret 作为最后一条重放。
static Words build_ret_x0(u32 hid, u64 thunk_va, u64 label_va, u64 target_va, u32 orig_insn) {
    Words w;
    w.push_back(0xD10083FFu);                 // sub  sp, sp, #32
    w.push_back(0xF9000FFEu);                 // str  x30, [sp, #24]
    w.push_back(0xF9000BE0u);                 // str  x0,  [sp, #16]
    emit_mov_id(w, 0, hid);                   // mov  x0, #hid (32 位)
    u64 iv = thunk_va + 4 * (u64)w.size();
    w.push_back(adrp(1, (label_va & ~(u64)0xFFF) - (iv & ~(u64)0xFFF)));
    w.push_back(add_lo12(1, 1, label_va));
    w.push_back(0xF9400BE2u);                 // ldr  x2, [sp, #16]
    w.push_back(bl(target_va - (thunk_va + 4 * (u64)w.size())));
    w.push_back(0xF9400FFEu);                 // ldr  x30, [sp, #24]
    w.push_back(0x910083FFu);                 // add  sp, sp, #32
    w.push_back(orig_insn);                   // ret
    return w;
}

// ============================================================================
//  ELF 结构读取
// ============================================================================
struct Ehdr {
    u64 phoff, shoff;
    u16 phentsize, phnum, shentsize, shnum, shstrndx;
};

static u64 rd64(const std::string &b, size_t off) {
    u64 v = 0;
    std::memcpy(&v, b.data() + off, 8);
    return v;
}
static u32 rd32(const std::string &b, size_t off) {
    u32 v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}
static u16 rd16(const std::string &b, size_t off) {
    u16 v = 0;
    std::memcpy(&v, b.data() + off, 2);
    return v;
}

static Ehdr parseEhdr(const std::string &b) {
    Ehdr h;
    h.phoff     = rd64(b, 0x20);
    h.shoff     = rd64(b, 0x28);
    h.phentsize = rd16(b, 0x36);
    h.phnum     = rd16(b, 0x38);
    h.shentsize = rd16(b, 0x3a);
    h.shnum     = rd16(b, 0x3c);
    h.shstrndx  = rd16(b, 0x3e);
    return h;
}

// ELF64 小端 section header 布局：name,type,flags,addr,offset,size,link,info,align,entsize
struct Sec {
    std::string name;
    u32 idx, type;
    u64 flags, addr, off, size, align, entsize;
};

static Sec parseSec(const std::string &obj, const Ehdr &H, int i,
                    const std::string &strtab, size_t strbase) {
    size_t base = (size_t)(H.shoff + (u64)i * H.shentsize);
    Sec s;
    u32 nameoff = rd32(obj, base + 0);
    s.idx     = (u32)i;
    s.type    = rd32(obj, base + 4);
    s.flags   = rd64(obj, base + 8);
    s.addr    = rd64(obj, base + 16);
    s.off     = rd64(obj, base + 24);
    s.size    = rd64(obj, base + 32);
    s.align   = rd64(obj, base + 48);
    s.entsize = rd64(obj, base + 56);
    // 从 shstrtab 里取名字
    size_t e = strtab.find('\0', (size_t)(strbase + nameoff));
    if (e == std::string::npos) e = strtab.size();
    s.name = strtab.substr(strbase + nameoff, e - (strbase + nameoff));
    return s;
}

// 对齐（与 Python 的 align 完全等价：向上取整）
static u64 alignUp(u64 x, u64 a) {
    if (a == 0) return x;
    return (x + a - 1) / a * a;
}

// 覆盖写入：需要时自动扩容
static void put(std::string &img, size_t off, const void *data, size_t len) {
    size_t need = off + len;
    if (img.size() < need) img.resize(need, '\0');
    std::memcpy(&img[off], data, len);
}
static void putU32(std::string &img, size_t off, u32 v) { put(img, off, &v, 4); }
static void putU64(std::string &img, size_t off, u64 v) { put(img, off, &v, 8); }
static void putU16(std::string &img, size_t off, u16 v) { put(img, off, &v, 2); }

static u32 getU32(const std::string &img, size_t off) {
    return rd32(img, off);
}

// ============================================================================
//  主流程
// ============================================================================
struct Slot {
    u64 addr;
    u32 hid;
    std::string lbl;
    std::string mode;              // "entry" / "mid"
    int hoist;                     // entry：需要跟着搬走的前导指令条数
    std::string kind;              // mid：call / inline / x0 / plain
    std::vector<std::pair<u32, std::string> > alias_lbl;   // 同址别名标签
    std::vector<std::pair<u32, u64> > alias_resolved;      // 别名 -> label VA
};

// 解析 hooks_map2.json：[[hid, fn, lbl, hoist], ...]
// entry 需要按函数名查 SYMS 再取地址，所以把 fn 一并带出来
struct EntEnt { u32 hid; std::string fn, lbl; int hoist; };
static std::vector<EntEnt> loadEnt(const std::string &path) {
    JVal v = loadJson(path);
    if (!v.isArr()) die("hooks_map2.json 顶层应为数组: " + path);
    std::vector<EntEnt> out;
    for (size_t i = 0; i < v.arr.size(); i++) {
        const JVal &e = v.arr[i];
        if (!e.isArr() || e.arr.size() < 4) die("hooks_map2.json 条目格式非法");
        EntEnt x;
        x.hid = (u32)e.arr[0].num;
        x.fn = e.arr[1].s;
        x.lbl = e.arr[2].s;
        x.hoist = (int)e.arr[3].num;
        out.push_back(x);
    }
    return out;
}

// 解析 midpoints5.json：[{hid,site,lbl,kind}, ...]
struct MidEnt { u32 hid; u64 site; std::string lbl, kind; };
static std::vector<MidEnt> loadMid(const std::string &path) {
    JVal v = loadJson(path);
    if (!v.isArr()) die("midpoints5.json 顶层应为数组: " + path);
    std::vector<MidEnt> out;
    for (size_t i = 0; i < v.arr.size(); i++) {
        const JVal &e = v.arr[i];
        if (!e.isObj()) die("midpoints5.json 条目应为对象");
        const JVal *ph = e.get("hid");
        const JVal *ps = e.get("site");
        const JVal *pl = e.get("lbl");
        const JVal *pk = e.get("kind");
        if (!ph || !ps || !pl) die("midpoints5.json 条目缺字段");
        MidEnt m;
        m.hid = (u32)ph->num;
        // site 是 "0x58890" 这样的十六进制字符串
        m.site = std::strtoull(ps->s.c_str(), nullptr, 16);
        m.lbl = pl->s;
        m.kind = pk ? pk->s : "call";
        out.push_back(m);
    }
    return out;
}

// 解析 pltmap.json：{symbol: addr}
static std::map<std::string, u64> loadPlt(const std::string &path) {
    JVal v = loadJson(path);
    if (!v.isObj()) die("pltmap.json 顶层应为对象: " + path);
    std::map<std::string, u64> out;
    for (size_t i = 0; i < v.obj.size(); i++)
        out[v.obj[i].first] = (u64)v.obj[i].second.num;
    return out;
}

// 解析 syms.json：{symbol: {addr, size}}
static std::map<std::string, u64> loadSyms(const std::string &path) {
    JVal v = loadJson(path);
    if (!v.isObj()) die("syms.json 顶层应为对象: " + path);
    std::map<std::string, u64> out;
    for (size_t i = 0; i < v.obj.size(); i++) {
        const JVal &o = v.obj[i].second;
        const JVal *pa = o.get("addr");
        if (!pa) die("syms.json 条目缺 addr: " + v.obj[i].first);
        out[v.obj[i].first] = (u64)pa->num;
    }
    return out;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        std::fprintf(stderr,
            "用法: %s <宿主ELF> <目标.o> <输出文件> [元数据目录]\n"
            "\n"
            "  宿主ELF    原始的 bash 可执行文件（不会被修改）\n"
            "  目标.o     要注入的目标文件（须为 AArch64 PIC 目标文件）\n"
            "  输出文件   生成的注入版可执行文件\n"
            "  元数据目录 存放 pltmap.json / syms.json / hooks_map2.json /\n"
            "             midpoints5.json 的目录，默认取当前目录\n",
            argc > 0 ? argv[0] : "binject");
        return 2;
    }

    std::string hostPath = argv[1];
    std::string objPath  = argv[2];
    std::string outPath  = argv[3];
    std::string metaDir  = (argc >= 5) ? std::string(argv[4]) : std::string(".");
    if (!metaDir.empty() && metaDir[metaDir.size() - 1] != '/') metaDir += "/";

    const u64 PAGE = 0x4000;
    const u64 STRIDE = 0x200;

    std::string src = readAll(hostPath);
    std::string obj = readAll(objPath);
    if (src.size() < 0x40) die("宿主文件太小，不是 ELF");
    if (obj.size() < 0x40) die("目标文件太小，不是 ELF");
    if ((u8)src[0] != 0x7f || src[1] != 'E' || src[2] != 'L' || src[3] != 'F')
        die("宿主文件不是 ELF");
    if ((u8)obj[0] != 0x7f || obj[1] != 'E' || obj[2] != 'L' || obj[3] != 'F')
        die("目标文件不是 ELF");
    if ((u8)src[4] != 2 || (u8)obj[4] != 2) die("只支持 ELF64");
    if ((u8)src[5] != 1 || (u8)obj[5] != 1) die("只支持小端");
    if (rd16(src, 0x12) != 183 || rd16(obj, 0x12) != 183)
        die("只支持 AArch64 (e_machine=183)");

    std::map<std::string, u64> PLT  = loadPlt(metaDir + "pltmap.json");
    std::map<std::string, u64> SYMS = loadSyms(metaDir + "syms.json");
    std::vector<EntEnt> ENTRY = loadEnt(metaDir + "hooks_map2.json");
    std::vector<MidEnt> MIDS  = loadMid(metaDir + "midpoints5.json");

    // ---------------------------------------------------------------- 解析目标 .o
    Ehdr OH = parseEhdr(obj);
    Sec shstrH = parseSec(obj, OH, OH.shstrndx, obj, 0);
    // 取 .shstrtab 的原始字节用于解析名字
    std::string oStrTab = obj.substr((size_t)shstrH.off, (size_t)shstrH.size);

    std::map<std::string, Sec> secs;
    for (int i = 0; i < OH.shnum; i++) {
        Sec s = parseSec(obj, OH, i, oStrTab, 0);
        secs[s.name] = s;
    }
    if (!secs.count(".text")) die("目标文件缺少 .text");
    if (!secs.count(".trans_bss")) die("目标文件缺少 .trans_bss");

    const Sec &TEXT = secs[".text"];
    const Sec &BSS  = secs[".trans_bss"];

    // ---- 需要搬走的只读 section：SHF_ALLOC 且非 NOBITS 且非可写 ----
    const u64 SHF_ALLOC = 0x2, SHF_WRITE = 0x1;
    const u32 SHT_NOBITS = 8;
    std::vector<std::string> ro_secs;
    for (std::map<std::string, Sec>::iterator it = secs.begin(); it != secs.end(); ++it) {
        const std::string &nm = it->first;
        const Sec &s = it->second;
        if (nm == ".text" || nm == ".trans_bss") continue;
        if (!(s.flags & SHF_ALLOC)) continue;
        if (s.type == SHT_NOBITS) continue;
        if (s.flags & SHF_WRITE) continue;
        if (s.size == 0) continue;
        ro_secs.push_back(nm);
    }
    // 主 rodata 放最前，其余按名字稳定排序
    std::sort(ro_secs.begin(), ro_secs.end(),
              [](const std::string &a, const std::string &b) {
                  int ka = (a == ".rodata.str1.8") ? 0 : 1;
                  int kb = (b == ".rodata.str1.8") ? 0 : 1;
                  if (ka != kb) return ka < kb;
                  return a < b;
              });

    std::printf("ro sections to copy:");
    for (size_t i = 0; i < ro_secs.size(); i++) std::printf(" %s", ro_secs[i].c_str());
    std::printf("\n");

    // ---------------------------------------------------------------- 收集站点
    std::vector<Slot> slots;
    for (size_t i = 0; i < ENTRY.size(); i++) {
        const EntEnt &e = ENTRY[i];
        if (!SYMS.count(e.fn))
            die("入口 hook 引用了未知符号: " + e.fn);
        Slot s;
        s.addr = SYMS[e.fn];
        s.hid = e.hid;
        s.lbl = e.lbl;
        s.mode = "entry";
        s.hoist = e.hoist;
        s.kind = "";
        slots.push_back(s);
    }
    for (size_t i = 0; i < MIDS.size(); i++) {
        const MidEnt &m = MIDS[i];
        Slot s;
        s.addr = m.site;
        s.hid = m.hid;
        s.lbl = m.lbl;
        s.mode = "mid";
        s.hoist = 0;
        s.kind = m.kind;
        slots.push_back(s);
    }

    // 同址去重：entry 优先于 mid；同 mode 同地址则合并为别名
    std::map<u64, size_t> byAddr;
    std::vector<Slot> uniq;
    std::vector<std::string> midDropped;
    for (size_t i = 0; i < slots.size(); i++) {
        Slot &s = slots[i];
        if (byAddr.count(s.addr)) {
            Slot &keeper = uniq[byAddr[s.addr]];
            if (keeper.mode == "entry" && s.mode == "mid") {
                midDropped.push_back(s.lbl);
                continue;
            }
            if (keeper.mode == "mid" && s.mode == "entry") {
                midDropped.push_back(keeper.lbl);
                uniq[byAddr[s.addr]] = s;
                continue;
            }
            if (keeper.hid != s.hid)
                keeper.alias_lbl.push_back(std::make_pair(s.hid, s.lbl));
            continue;
        }
        byAddr[s.addr] = uniq.size();
        uniq.push_back(s);
    }
    slots.swap(uniq);

    size_t aliasCnt = 0;
    for (size_t i = 0; i < slots.size(); i++) aliasCnt += slots[i].alias_lbl.size();
    std::printf("slots: %zu unique, %zu alias labels\n", slots.size(), aliasCnt);
    if (!midDropped.empty()) {
        std::set<std::string> u(midDropped.begin(), midDropped.end());
        std::printf("entry/mid collide, entry wins:");
        for (std::set<std::string>::iterator it = u.begin(); it != u.end(); ++it)
            std::printf(" %s", it->c_str());
        std::printf("\n");
    }

    // ---------------------------------------------------------------- 布局
    Ehdr SH = parseEhdr(src);
    std::vector<std::string> ph;                       // 每条 program header 的原始字节
    for (int i = 0; i < SH.phnum; i++) {
        size_t st = (size_t)(SH.phoff + (u64)i * SH.phentsize);
        ph.push_back(src.substr(st, SH.phentsize));
    }

    struct Prog { u32 t, f; u64 off, va, fsz, msz, alg; };
    auto getph = [&](size_t i) -> Prog {
        const std::string &b = ph[i];
        Prog p;
        p.t = rd32(b, 0);
        p.f = rd32(b, 4);
        p.off = rd64(b, 8);
        p.va  = rd64(b, 16);
        p.fsz = rd64(b, 32);
        p.msz = rd64(b, 40);
        p.alg = rd64(b, 48);
        return p;
    };
    // 与 Python 的 mk_prog 一致：p_paddr 取 va
    auto mkProg = [&](u32 t, u32 f, u64 off, u64 va, u64 fsz, u64 msz, u64 alg) -> std::string {
        std::string b;
        b.resize(56, '\0');
        putU32(b, 0, t);
        putU32(b, 4, f);
        putU64(b, 8, off);
        putU64(b, 16, va);
        putU64(b, 24, va);
        putU64(b, 32, fsz);
        putU64(b, 40, msz);
        putU64(b, 48, alg);
        return b;
    };

    u64 maxv = 0;
    for (size_t i = 0; i < ph.size(); i++) {
        Prog p = getph(i);
        if (p.t == 1 && p.va + p.msz > maxv) maxv = p.va + p.msz;
    }
    u64 CODE_VA = alignUp(maxv, PAGE);
    u64 CODE_OFF = CODE_VA;
    auto rdOffOf = [&](u64 va) -> u64 { return CODE_OFF + (va - CODE_VA); };

    u64 text_va = CODE_VA;
    u64 thunk0 = alignUp(CODE_VA + TEXT.size, 16);
    u64 rod_va = alignUp(thunk0 + STRIDE * (u64)(slots.size() + 8), 16);

    std::map<std::string, u64> ro_layout;
    u64 cur = rod_va;
    for (size_t i = 0; i < ro_secs.size(); i++) {
        const Sec &s = secs[ro_secs[i]];
        u64 a = s.entsize ? s.entsize : 8;
        if (a < 8) a = 8;
        cur = alignUp(cur, a);
        ro_layout[ro_secs[i]] = cur;
        cur += s.size;
    }
    u64 rod_end = cur;

    u64 lbl_va = alignUp(rod_end, 8);
    std::vector<u64> labels;
    cur = lbl_va;
    for (size_t i = 0; i < slots.size(); i++) {
        labels.push_back(cur);
        cur = alignUp(cur + (u64)slots[i].lbl.size() + 1, 8);
    }
    u64 lbl_end = cur;
    // 8 个 16 字节的保留槽（与 Python 版完全一致；lbl_end 仅为对齐占位）
    static_cast<void>(lbl_end);
    for (int i = 0; i < 8; i++) cur = alignUp(cur + 16, 8);
    u64 alias_va = cur;
    u64 NEWPH = (u64)SH.phnum + 2;
    u64 phsz = NEWPH * 56;

    std::string img = src;
    if (img.size() < CODE_OFF) img.resize((size_t)CODE_OFF, '\0');

    // ---------------------------------------------------------------- 别名标签落盘
    u64 acur = alias_va;
    for (size_t i = 0; i < slots.size(); i++) {
        for (size_t k = 0; k < slots[i].alias_lbl.size(); k++) {
            u32 ahid = slots[i].alias_lbl[k].first;
            const std::string &albl = slots[i].alias_lbl[k].second;
            put(img, (size_t)acur, albl.c_str(), albl.size() + 1);
            slots[i].alias_resolved.push_back(std::make_pair(ahid, acur));
            acur = alignUp(acur + (u64)albl.size() + 1, 8);
        }
    }
    u64 code_end = alignUp(acur + 16, PAGE);
    u64 ro_end = alignUp(code_end, PAGE);
    u64 bss_off = ro_end;
    u64 bss_va = CODE_VA + (ro_end - CODE_OFF);
    u64 phdr_va = alignUp(bss_va + BSS.size, 8);
    u64 phdr_off = rdOffOf(phdr_va);
    u64 code_total = ro_end - CODE_OFF;
    u64 data_total = (phdr_va - bss_va) + phsz;
    std::printf("layout: text=%#llx thunk=%#llx rod=%#llx codesz=%#llx bss=%#llx datasz=%#llx phdr=%#llx\n",
                (unsigned long long)text_va, (unsigned long long)thunk0,
                (unsigned long long)rod_va, (unsigned long long)code_total,
                (unsigned long long)bss_va, (unsigned long long)data_total,
                (unsigned long long)phdr_va);

    u64 need = CODE_OFF + code_total + data_total;
    if (img.size() < need) img.resize((size_t)need, '\0');

    // .text 原样搬过去
    put(img, (size_t)CODE_OFF, obj.data() + TEXT.off, (size_t)TEXT.size);
    // 只读 section
    for (size_t i = 0; i < ro_secs.size(); i++) {
        const Sec &s = secs[ro_secs[i]];
        put(img, (size_t)ro_layout[ro_secs[i]], obj.data() + s.off, (size_t)s.size);
    }
    // 主标签
    for (size_t i = 0; i < slots.size(); i++)
        put(img, (size_t)labels[i], slots[i].lbl.c_str(), slots[i].lbl.size() + 1);

    std::map<std::string, u64> secva;
    secva[".text"] = text_va;
    secva[".trans_bss"] = bss_va;
    for (size_t i = 0; i < ro_secs.size(); i++)
        secva[ro_secs[i]] = ro_layout[ro_secs[i]];

    // ---------------------------------------------------------------- 符号与重定位表
    const Sec &rela   = secs[".rela.text"];
    const Sec &symtab = secs[".symtab"];
    const Sec &strtab = secs[".strtab"];
    std::string OSYM = obj.substr((size_t)symtab.off, (size_t)symtab.size);
    std::string OSTR2 = obj.substr((size_t)strtab.off, (size_t)strtab.size);

    struct GSym { std::string name; u16 shndx; u64 value; };
    auto gsym = [&](u32 i) -> GSym {
        size_t b = (size_t)i * (size_t)symtab.entsize;
        GSym s;
        u32 nmoff = rd32(OSYM, b + 0);
        s.shndx = rd16(OSYM, b + 6);
        s.value = rd64(OSYM, b + 8);
        size_t e = OSTR2.find('\0', nmoff);
        if (e == std::string::npos) e = OSTR2.size();
        s.name = OSTR2.substr(nmoff, e - nmoff);
        return s;
    };

    std::map<u32, std::string> secNameByIdx;
    for (std::map<std::string, Sec>::iterator it = secs.begin(); it != secs.end(); ++it)
        secNameByIdx[it->second.idx] = it->first;

    u64 relaCount = rela.size / rela.entsize;

    // ---- 前置校验：被引用的 section 必须都安排好了 VA ----
    {
        std::vector<std::string> uncovered;
        for (u64 i = 0; i < relaCount; i++) {
            size_t b = (size_t)(rela.off + i * rela.entsize);
            u64 r_info = rd64(obj, b + 8);
            GSym sy = gsym((u32)(r_info >> 32));
            if (sy.shndx == 0) continue;
            std::map<u32, std::string>::iterator sn = secNameByIdx.find(sy.shndx);
            std::string nm = (sn == secNameByIdx.end()) ? std::string("<unknown>") : sn->second;
            if (!secva.count(nm)) uncovered.push_back(nm + "(" + sy.name + ")");
        }
        if (!uncovered.empty()) {
            std::set<std::string> u(uncovered.begin(), uncovered.end());
            std::string msg = "重定位引用了未安排 VA 的 section: ";
            int n = 0;
            for (std::set<std::string>::iterator it = u.begin(); it != u.end() && n < 20; ++it, ++n) {
                if (n) msg += ", ";
                msg += *it;
            }
            die(msg);
        }
        std::printf("precheck: all referenced sections covered\n");
    }

    // ---- 逐条重定位 ----
    std::map<std::string, u64> resolved;
    std::vector<std::string> bad;
    for (u64 i = 0; i < relaCount; i++) {
        size_t b = (size_t)(rela.off + i * rela.entsize);
        u64 r_off  = rd64(obj, b + 0);
        u64 r_info = rd64(obj, b + 8);
        i64 r_add  = (i64)rd64(obj, b + 16);
        u32 rt = (u32)(r_info & 0xffffffffULL);
        GSym sy = gsym((u32)(r_info >> 32));
        size_t loc = (size_t)(CODE_OFF + r_off);

        u64 sa = 0;
        if (sy.shndx == 0) {
            if (PLT.count(sy.name))       sa = PLT[sy.name];
            else if (SYMS.count(sy.name)) sa = SYMS[sy.name];
            else { bad.push_back(sy.name); continue; }
        } else {
            std::map<u32, std::string>::iterator sn = secNameByIdx.find(sy.shndx);
            std::string nm = (sn == secNameByIdx.end()) ? std::string() : sn->second;
            if (!secva.count(nm)) { bad.push_back(sy.name); continue; }
            sa = secva[nm] + sy.value;
        }
        resolved[sy.name] = sa;

        u64 P = text_va + r_off;
        u32 ins = getU32(img, loc);

        if (rt == 0x113) {                    // ADR_PREL_PG_HI21
            i64 d = (i64)(((sa + (u64)r_add) & ~(u64)0xFFF)) - (i64)(P & ~(u64)0xFFF);
            i64 pgi = d >> 12;
            ins = (ins & 0x9f00001fu) | (((u32)pgi & 3u) << 29) | ((((u32)(pgi >> 2)) & 0x7ffffu) << 5);
        } else if (rt == 0x115) {             // ADD_ABS_LO12_NC
            ins = (ins & ~(0xfffu << 10)) | (((u32)(sa + (u64)r_add) & 0xfffu) << 10);
        } else if (rt == 0x112) {             // ADR_PREL_LO21
            i64 d = (i64)(sa + (u64)r_add) - (i64)P;
            if (d < -((i64)1 << 20) || d >= ((i64)1 << 20)) {
                bad.push_back("adr_range:" + sy.name);
                continue;
            }
            ins = (ins & 0x9f00001fu) | (((u32)d & 3u) << 29) | ((((u32)(d >> 2)) & 0x7ffffu) << 5);
        } else if (rt == 0x116 || rt == 0x11c || rt == 0x11d || rt == 0x11e || rt == 0x12b) {
            // LDST{8,16,32,64,128}_ABS_LO12_NC：imm12 = ((S+A) & 0xfff) >> shift
            int shift = (rt == 0x116) ? 0 : (rt == 0x11c) ? 1 : (rt == 0x11d) ? 2
                      : (rt == 0x11e) ? 3 : 4;
            u64 pageoff = (sa + (u64)r_add) & 0xfffu;
            if (pageoff & (((u64)1 << shift) - 1)) {
                bad.push_back("ldst_align:" + sy.name);
                continue;
            }
            ins = (ins & ~(0xfffu << 10)) | (((u32)(pageoff >> shift) & 0xfffu) << 10);
        } else if (rt == 0x11a || rt == 0x11b) {   // JUMP26 / CALL26
            i64 off = (i64)(sa + (u64)r_add) - (i64)P;
            ins = (ins & 0xfc000000u) | (((u32)(off >> 2)) & 0x3ffffffu);
        } else {
            char tmp[32];
            std::snprintf(tmp, sizeof tmp, "rt%x", rt);
            bad.push_back(tmp);
            continue;
        }
        putU32(img, loc, ins);
    }
    std::printf("relocs: resolved=%zu bad=%zu\n", resolved.size(), bad.size());
    if (!bad.empty()) {
        std::printf("  UNRESOLVED:");
        for (size_t i = 0; i < bad.size() && i < 12; i++) std::printf(" %s", bad[i].c_str());
        std::printf("\n");
        die("重定位失败");
    }

    // ---------------------------------------------------------------- core 符号
    std::map<std::string, u64> coreSyms;
    u64 symCount = symtab.size / symtab.entsize;
    for (u64 i = 1; i < symCount; i++) {
        GSym sy = gsym((u32)i);
        if (sy.name.empty() || sy.shndx == 0) continue;
        std::map<u32, std::string>::iterator sn = secNameByIdx.find(sy.shndx);
        if (sn == secNameByIdx.end()) continue;
        if (!secva.count(sn->second)) continue;
        coreSyms[sy.name] = secva[sn->second] + sy.value;
    }
    if (!coreSyms.count("trans_h_void"))      die("core 缺少符号 trans_h_void");
    if (!coreSyms.count("trans_h_ret_text"))  die("core 缺少符号 trans_h_ret_text");
    u64 VOID    = coreSyms["trans_h_void"];
    u64 RETTEXT = coreSyms["trans_h_ret_text"];
    std::printf("trans_h_void=%#llx  trans_h_ret_text=%#llx\n",
                (unsigned long long)VOID, (unsigned long long)RETTEXT);

    // ---------------------------------------------------------------- 生成 thunk
    size_t maxsz = 0;
    for (size_t i = 0; i < slots.size(); i++) {
        Slot &s = slots[i];
        u64 tv = thunk0 + (u64)i * STRIDE;
        u64 a = s.addr;
        Words words;
        if (s.mode == "entry") {
            // 入口处：把被覆盖的 hoist 条指令原样搬到 thunk 末尾，再跳回原位续跑
            std::vector<u32> hoisted;
            for (int k = 0; k < s.hoist; k++)
                hoisted.push_back(getU32(img, (size_t)(a + 4 * (u64)k)));
            words = thunk_head(s.hid, tv, labels[i], VOID, s.alias_resolved);
            for (size_t k = 0; k < hoisted.size(); k++) words.push_back(hoisted[k]);
            words.push_back(b_(a + 4 * (u64)s.hoist - (tv + 4 * (u64)words.size())));
        } else {
            u32 orig = getU32(img, (size_t)a);
            if (s.kind == "x0")
                words = build_ret_x0(s.hid, tv, labels[i], RETTEXT, orig);
            else
                words = build_mid(s.hid, tv, labels[i], VOID, orig, a + 4, a, s.alias_resolved);
        }
        size_t blobLen = words.size() * 4;
        if (blobLen > STRIDE) {
            char tmp[256];
            std::snprintf(tmp, sizeof tmp, "槽位 %zu (%s) 溢出: %zu > %llu",
                          i, s.lbl.c_str(), blobLen, (unsigned long long)STRIDE);
            die(tmp);
        }
        if (blobLen > maxsz) maxsz = blobLen;
        // 小端写入
        for (size_t k = 0; k < words.size(); k++)
            putU32(img, (size_t)(tv + 4 * (u64)k), words[k]);
        // 站点首指令改写为 b <thunk>
        putU32(img, (size_t)a, b_(tv - a));
    }
    std::printf("thunks: %zu, max %zu bytes (stride %llu)\n",
                slots.size(), maxsz, (unsigned long long)STRIDE);

    // ---------------------------------------------------------------- program headers
    ph[0] = mkProg(6, 4, phdr_off, phdr_va, phsz, phsz, 8);            // PT_PHDR
    ph.push_back(mkProg(1, 5, CODE_OFF, CODE_VA, code_total, code_total, PAGE));   // R+X
    ph.push_back(mkProg(1, 6, bss_off, bss_va, data_total, data_total, PAGE));     // R+W

    for (size_t k = 0; k < ph.size(); k++)
        put(img, (size_t)(phdr_off + (u64)k * 56), ph[k].data(), 56);
    putU64(img, 0x20, phdr_off);          // e_phoff
    putU16(img, 0x38, (u16)NEWPH);        // e_phnum

    // 追加原有 section header 表（保持 readelf/工具链可见）
    u64 shoff_new = alignUp(img.size(), 8);
    if (img.size() < shoff_new) img.resize((size_t)shoff_new, '\0');
    img += src.substr((size_t)SH.shoff, (size_t)((u64)SH.shnum * SH.shentsize));
    putU64(img, 0x28, shoff_new);         // e_shoff

    // ---------------------------------------------------------------- 落盘
    {
        std::string tmpPath = outPath + ".tmp";
        FILE *f = std::fopen(tmpPath.c_str(), "wb");
        if (!f) die("无法写入: " + tmpPath);
        if (!img.empty() && std::fwrite(img.data(), 1, img.size(), f) != img.size()) {
            std::fclose(f);
            std::remove(tmpPath.c_str());
            die("写入不完整: " + tmpPath);
        }
        std::fflush(f);
        std::fclose(f);
        std::remove(outPath.c_str());
        if (std::rename(tmpPath.c_str(), outPath.c_str()) != 0)
            die("无法移动到目标路径: " + outPath);
    }
    std::printf("wrote %s  %zu bytes\n", outPath.c_str(), img.size());
    std::printf("CODE_VA=%#llx TEXT_SIZE=%#llx BSS_VA=%#llx BSS_SIZE=%#llx ROD_VA=%#llx\n",
                (unsigned long long)CODE_VA, (unsigned long long)TEXT.size,
                (unsigned long long)bss_va, (unsigned long long)BSS.size,
                (unsigned long long)rod_va);
    return 0;
}
