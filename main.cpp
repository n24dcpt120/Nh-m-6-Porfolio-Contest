// Portfolio Contest - backend C++ (cpp-httplib 0.18.x + SQLite), CSDL theo báo cáo
#include "httplib.h"
#include "sqlite3.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>
using namespace std;

sqlite3* db;
map<string, int> sess; // token -> UserID
mutex mu;
httplib::Server svr;

// ---------- tiện ích ----------
string esc(const string& s) {
    string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else if ((unsigned char)c < 32) o += ' ';
        else o += c;
    }
    return o;
}
sqlite3_stmt* prep(const string& sql, const vector<string>& p) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, sql.c_str(), -1, &st, 0);
    for (size_t i = 0; i < p.size(); i++) sqlite3_bind_text(st, i + 1, p[i].c_str(), -1, SQLITE_TRANSIENT);
    return st;
}
bool run(const string& sql, const vector<string>& p = {}) {
    lock_guard<mutex> l(mu);
    auto st = prep(sql, p);
    int r = sqlite3_step(st);
    sqlite3_finalize(st);
    return r == SQLITE_DONE;
}
int changed() { lock_guard<mutex> l(mu); return sqlite3_changes(db); }
long long lastId() { lock_guard<mutex> l(mu); return sqlite3_last_insert_rowid(db); }
string q(const string& sql, const vector<string>& p = {}) { // SELECT -> JSON
    lock_guard<mutex> l(mu);
    auto st = prep(sql, p);
    string o = "[";
    bool first = true;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (!first) o += ",";
        first = false;
        o += "{";
        for (int i = 0; i < sqlite3_column_count(st); i++) {
            if (i) o += ",";
            o += "\"" + string(sqlite3_column_name(st, i)) + "\":";
            int t = sqlite3_column_type(st, i);
            if (t == SQLITE_INTEGER) o += to_string(sqlite3_column_int64(st, i));
            else if (t == SQLITE_NULL) o += "null";
            else o += "\"" + esc((const char*)sqlite3_column_text(st, i)) + "\"";
        }
        o += "}";
    }
    sqlite3_finalize(st);
    return o + "]";
}
string one(const string& sql, const vector<string>& p = {}) { // giá trị cột đầu tiên của dòng đầu tiên ("" nếu không có)
    lock_guard<mutex> l(mu);
    auto st = prep(sql, p);
    string o;
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL) o = (const char*)sqlite3_column_text(st, 0);
    sqlite3_finalize(st);
    return o;
}
map<int, string> codes; // UserID -> mã xác nhận đổi mật khẩu (demo)
bool validName(const string& n) {
    if (n.size() < 3 || n.size() > 30) return false;
    for (unsigned char c : n) if (!(isalnum(c) || c == '_' || c == '.')) return false;
    return true;
}
string rnd(int n) {
    static random_device rd;
    string o; const char* h = "0123456789abcdef";
    for (int i = 0; i < n; i++) { int b = rd() % 256; o += h[b >> 4]; o += h[b & 15]; }
    return o;
}
string hashpw(const string& u, const string& p) { return to_string(hash<string>{}(u + "|muoi|" + p)); } // chỉ để học
string err(const string& m) { return "{\"error\":\"" + m + "\"}"; }
void js(httplib::Response& res, const string& b, int code = 200) {
    res.status = code;
    res.set_content(b, "application/json; charset=utf-8");
}
string P(const httplib::Request& r, const char* n) {
    if (r.has_param(n)) return r.get_param_value(n);
    if (r.has_file(n)) return r.get_file_value(n).content;
    return "";
}
string saveFile(const httplib::Request& r, const char* f, bool video) { // "" = không có file, "!" = sai định dạng
    if (!r.has_file(f)) return "";
    auto m = r.get_file_value(f);
    if (m.content.empty()) return "";
    string e = filesystem::path(m.filename).extension().string();
    for (auto& c : e) c = tolower(c);
    bool img = e == ".jpg" || e == ".jpeg" || e == ".png" || e == ".gif" || e == ".webp";
    if (!img && !(video && (e == ".mp4" || e == ".webm"))) return "!";
    string n = rnd(8) + e;
    ofstream("uploads/" + n, ios::binary).write(m.content.data(), m.content.size());
    return n;
}
string tok(const httplib::Request& r) {
    auto c = r.get_header_value("Cookie");
    auto k = c.find("t=");
    return k == string::npos ? "" : c.substr(k + 2, 32);
}
const string ALIVE = "Status='active' AND (ExpiresAt IS NULL OR ExpiresAt='' OR date('now')<=ExpiresAt)";
struct U { int id = 0; string role; };
U cur(const httplib::Request& r) {
    U u; int id = 0;
    { lock_guard<mutex> l(mu); auto it = sess.find(tok(r)); if (it == sess.end()) return u; id = it->second; }
    string j = q("SELECT Role role FROM users WHERE UserID=? AND " + ALIVE, {to_string(id)});
    if (j == "[]") return u;
    u.id = id; u.role = j.substr(j.find(":\"") + 2); u.role = u.role.substr(0, u.role.find('"'));
    return u;
}
#define H(m, path) svr.m(path, [](const httplib::Request& req, httplib::Response& res)
#define NEED(c) U u = cur(req); if (!(c)) { js(res, err("Không có quyền hoặc chưa đăng nhập"), 403); return; }
#define STAFF (u.id && u.role != "user")
#define OK js(res, "{\"ok\":1}")
#define UID to_string(u.id)
// điều kiện thời gian nộp bài / bình chọn (alias bảng contests là c)
const string SUBOK = "c.Status='open' AND date('now')>=c.StartDate AND date('now')<=c.EndDate";
const string VOTEOK = "c.Status='open' AND date('now')>=c.VoteStart AND date('now')<=c.VoteEnd";
// tác phẩm đang được duyệt trong cuộc thi còn mở -> không được sửa/xóa
// được sửa tên/mô tả khi: chưa được duyệt, hoặc được duyệt chưa quá 24 giờ
const string ELOCK = "SELECT 1 FROM participations pa WHERE pa.ProductID=products.ProductID AND pa.Status='approved' AND (pa.ApprovedAt IS NULL OR pa.ApprovedAt<datetime('now','-1 day'))";
const string WBASE = "SELECT pa.ParticipationID pid,pr.ProductID id,pr.Title title,pr.Description descr,pr.Image image,pr.Category category,pa.ContestID contest_id,c.Name contest,"
    "u.Username username,COALESCE(NULLIF(pf.FullName,''),u.Username) author,COALESCE(pf.Avatar,'') avatar,u.UserID uid,"
    "(SELECT COUNT(*) FROM votes v WHERE v.ProductID=pr.ProductID AND v.ContestID=pa.ContestID AND v.Status='valid') votes "
    "FROM participations pa JOIN products pr ON pr.ProductID=pa.ProductID JOIN users u ON u.UserID=pr.UserID JOIN contests c ON c.ContestID=pa.ContestID "
    "LEFT JOIN profiles pf ON pf.UserID=u.UserID WHERE pa.Status='approved' AND pr.Status='active'";
const string LOCKED = "SELECT 1 FROM participations pa JOIN contests c ON c.ContestID=pa.ContestID WHERE pa.ProductID=products.ProductID AND pa.Status='approved' AND c.Status='open' AND (pa.ApprovedAt IS NULL OR pa.ApprovedAt<datetime('now','-1 day'))";

// tác phẩm xem được công khai: chưa tham gia cuộc thi nào, hoặc đã được duyệt ở ít nhất 1 cuộc thi (chủ tác phẩm luôn xem được; tham số ? = UserID người xem)
const string PVIS = "(pr.UserID=? OR NOT EXISTS(SELECT 1 FROM participations x WHERE x.ProductID=pr.ProductID) OR EXISTS(SELECT 1 FROM participations x WHERE x.ProductID=pr.ProductID AND x.Status='approved'))";

vector<string> cform(const httplib::Request& r) {
    string s = P(r, "start_date"), e = P(r, "end_date"), vs = P(r, "vote_start"), ve = P(r, "vote_end");
    if (vs.empty()) vs = s;
    if (ve.empty()) ve = e;
    return {P(r, "title"), P(r, "theme"), P(r, "descr"), P(r, "rules"), P(r, "prize"), s, e, vs, ve};
}
bool cvalid(const vector<string>& v) { return !v[0].empty() && !v[5].empty() && !v[6].empty() && v[6] >= v[5] && v[8] >= v[7]; }
bool owns(const U& u, const string& cid) { // admin hoặc người tạo cuộc thi
    return q("SELECT 1 FROM contests WHERE ContestID=? AND (?='admin' OR CreatedBy=?)", {cid, u.role, to_string(u.id)}) != "[]";
}

int main() {
    sqlite3_open("portfolio.db", &db);
    sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS users(UserID INTEGER PRIMARY KEY, Username TEXT UNIQUE, Email TEXT DEFAULT '', Password TEXT, Role TEXT DEFAULT 'user', Status TEXT DEFAULT 'active', Warnings INTEGER DEFAULT 0, ExpiresAt TEXT, CreatedAt TEXT DEFAULT CURRENT_TIMESTAMP);"
        "CREATE TABLE IF NOT EXISTS profiles(ProfileID INTEGER PRIMARY KEY, UserID INTEGER UNIQUE, FullName TEXT DEFAULT '', Avatar TEXT DEFAULT '', Bio TEXT DEFAULT '', Website TEXT DEFAULT '', UpdatedAt TEXT);"
        "CREATE TABLE IF NOT EXISTS products(ProductID INTEGER PRIMARY KEY, UserID INTEGER, Title TEXT, Description TEXT, Image TEXT, Category TEXT DEFAULT '', Status TEXT DEFAULT 'active', CreatedAt TEXT DEFAULT CURRENT_TIMESTAMP, UpdatedAt TEXT);"
        "CREATE TABLE IF NOT EXISTS contests(ContestID INTEGER PRIMARY KEY, Name TEXT, Theme TEXT, Description TEXT, Rules TEXT, Prize TEXT, StartDate TEXT, EndDate TEXT, VoteStart TEXT, VoteEnd TEXT, Status TEXT DEFAULT 'open', CreatedBy INTEGER);"
        "CREATE TABLE IF NOT EXISTS participations(ParticipationID INTEGER PRIMARY KEY, ContestID INTEGER, UserID INTEGER, ProductID INTEGER, SubmittedAt TEXT DEFAULT CURRENT_TIMESTAMP, Status TEXT DEFAULT 'pending', Reason TEXT DEFAULT '');"
        "CREATE TABLE IF NOT EXISTS votes(VoteID INTEGER PRIMARY KEY, UserID INTEGER, ProductID INTEGER, ContestID INTEGER, CreatedAt TEXT DEFAULT CURRENT_TIMESTAMP, Status TEXT DEFAULT 'valid', UNIQUE(UserID,ProductID,ContestID));"
        "CREATE TABLE IF NOT EXISTS results(ResultID INTEGER PRIMARY KEY, ContestID INTEGER, ProductID INTEGER, VoteCount INTEGER, Ranking INTEGER, PublishedAt TEXT);"
        "CREATE TABLE IF NOT EXISTS reports(ReportID INTEGER PRIMARY KEY, ProductID INTEGER, ContestID INTEGER, UserID INTEGER, Reason TEXT, Status TEXT DEFAULT 'open', CreatedAt TEXT DEFAULT CURRENT_TIMESTAMP);",
        0, 0, 0);
    for (auto a : {"ALTER TABLE users ADD COLUMN Salt TEXT", "ALTER TABLE profiles ADD COLUMN Gender TEXT DEFAULT ''", "ALTER TABLE profiles ADD COLUMN Birthdate TEXT DEFAULT ''",
                   "ALTER TABLE contests ADD COLUMN Banner TEXT DEFAULT ''", "ALTER TABLE participations ADD COLUMN ApprovedAt TEXT",
                   "ALTER TABLE profiles ADD COLUMN Cover TEXT DEFAULT ''"})
        sqlite3_exec(db, a, 0, 0, 0); // lỗi "duplicate column" khi đã có -> bỏ qua
    run("INSERT OR IGNORE INTO users(Username,Password,Role) VALUES('admin',?, 'admin')", {hashpw("admin", "admin123")});
    run("UPDATE users SET Salt=Username WHERE Salt IS NULL OR Salt=''");
    filesystem::create_directory("uploads");

    // ----- tài khoản & hồ sơ -----
    H(Post, "/api/register") {
        string n = P(req, "username"), p = P(req, "password"), em = P(req, "email");
        if (!validName(n)) return js(res, err("Tên tài khoản 3-30 ký tự, chỉ gồm chữ, số, dấu _ và ."), 400);
        if (p.size() < 6) return js(res, err("Mật khẩu tối thiểu 6 ký tự"), 400);
        if (!em.empty() && em.find('@') == string::npos) return js(res, err("Email không hợp lệ"), 400);
        if (!one("SELECT 1 FROM users WHERE lower(Username)=lower(?)", {n}).empty()) return js(res, err("Tên tài khoản đã tồn tại"), 400);
        if (!run("INSERT INTO users(Username,Email,Password,Salt) VALUES(?,?,?,?)", {n, em, hashpw(n, p), n})) return js(res, err("Không tạo được tài khoản"), 500);
        OK; });
    H(Post, "/api/login") {
        string n = P(req, "username"), p = P(req, "password");
        string id = one("SELECT UserID FROM users WHERE Username=?", {n});
        if (id.empty()) return js(res, err("Sai tài khoản hoặc mật khẩu"), 401);
        string salt = one("SELECT COALESCE(NULLIF(Salt,''),Username) FROM users WHERE UserID=?", {id});
        if (one("SELECT 1 FROM users WHERE UserID=? AND Password=?", {id, hashpw(salt, p)}).empty()) return js(res, err("Sai tài khoản hoặc mật khẩu"), 401);
        if (one("SELECT 1 FROM users WHERE UserID=? AND " + ALIVE, {id}).empty()) return js(res, err("Tài khoản bị khóa hoặc đã hết hạn"), 403);
        string t = rnd(16);
        { lock_guard<mutex> l(mu); sess[t] = stoi(id); }
        res.set_header("Set-Cookie", "t=" + t + "; Path=/; HttpOnly; SameSite=Lax");
        OK; });
    H(Post, "/api/logout") { { lock_guard<mutex> l(mu); sess.erase(tok(req)); } OK; });
    H(Get, "/api/me") {
        U u = cur(req);
        js(res, u.id ? q("SELECT u.UserID id,u.Username username,u.Role role,COALESCE(NULLIF(p.FullName,''),u.Username) display,COALESCE(p.Avatar,'') avatar,"
                         "(SELECT COUNT(*) FROM participations pa JOIN contests c ON c.ContestID=pa.ContestID JOIN products pr ON pr.ProductID=pa.ProductID "
                         "WHERE pa.Status='pending' AND pr.Status='active' AND (u.Role='admin' OR (u.Role='organizer' AND c.CreatedBy=u.UserID))) pending "
                         "FROM users u LEFT JOIN profiles p ON p.UserID=u.UserID WHERE u.UserID=?", {UID}) : "[]"); });
    H(Get, "/api/profile") {
        U u = cur(req);
        string id = P(req, "id"); if (id.empty()) id = to_string(u.id);
        js(res, q("SELECT u.UserID id,u.Username username,CASE WHEN u.UserID=? THEN u.Email ELSE '' END email,COALESCE(p.FullName,'') fullname,COALESCE(p.Avatar,'') avatar,COALESCE(p.Cover,'') cover,"
                  "CASE WHEN u.UserID=? THEN COALESCE(p.Gender,'') ELSE '' END gender,CASE WHEN u.UserID=? THEN COALESCE(p.Birthdate,'') ELSE '' END birthdate "
                  "FROM users u LEFT JOIN profiles p ON p.UserID=u.UserID WHERE u.UserID=?", {UID, UID, UID, id})); });
    H(Post, "/api/profile") { // quản lý tài khoản
        NEED(u.id)
        string nm = P(req, "username"), fn = P(req, "fullname"), g = P(req, "gender"), bd = P(req, "birthdate");
        if (!validName(nm)) return js(res, err("Tên tài khoản 3-30 ký tự, chỉ gồm chữ, số, dấu _ và ."), 400);
        if (!one("SELECT 1 FROM users WHERE lower(Username)=lower(?) AND UserID!=?", {nm, UID}).empty()) return js(res, err("Tên tài khoản đã được người khác sử dụng"), 400);
        if (fn.size() > 80) return js(res, err("Tên hiển thị quá dài"), 400);
        if (g != "" && g != "Nam" && g != "Nữ" && g != "Khác") return js(res, err("Giới tính không hợp lệ"), 400);
        if (!bd.empty() && (one("SELECT date(?)", {bd}) != bd || bd > one("SELECT date('now','+1 day')"))) return js(res, err("Ngày sinh không hợp lệ"), 400);
        string av = saveFile(req, "avatar", false);
        if (av == "!") return js(res, err("Ảnh đại diện phải là jpg, png, gif hoặc webp"), 400);
        run("UPDATE users SET Salt=Username WHERE UserID=? AND (Salt IS NULL OR Salt='')", {UID}); // mật khẩu băm theo tên cũ -> giữ lại làm salt
        run("UPDATE users SET Username=? WHERE UserID=?", {nm, UID});
        run("INSERT INTO profiles(UserID,FullName,Gender,Birthdate,Avatar,UpdatedAt) VALUES(?,?,?,?,?,datetime('now')) ON CONFLICT(UserID) DO UPDATE SET "
            "FullName=excluded.FullName,Gender=excluded.Gender,Birthdate=excluded.Birthdate,UpdatedAt=excluded.UpdatedAt,"
            "Avatar=CASE WHEN excluded.Avatar='' THEN profiles.Avatar ELSE excluded.Avatar END",
            {UID, fn, g, bd, av});
        OK; });
    H(Post, "/api/password/code") { // demo: mã cố định 123456, không gửi email thật
        NEED(u.id)
        { lock_guard<mutex> l(mu); codes[u.id] = "123456"; }
        js(res, "{\"ok\":1,\"message\":\"Đã gửi mã xác nhận về email của bạn.\"}"); });
    H(Post, "/api/password") {
        NEED(u.id)
        string code = P(req, "code"), oldp = P(req, "old"), np = P(req, "new"), cf = P(req, "confirm"), want;
        { lock_guard<mutex> l(mu); auto it = codes.find(u.id); if (it != codes.end()) want = it->second; }
        if (want.empty() || code != want) return js(res, err("Mã xác nhận không đúng (hãy bấm Gửi mã trước)"), 400);
        string salt = one("SELECT COALESCE(NULLIF(Salt,''),Username) FROM users WHERE UserID=?", {UID});
        if (one("SELECT 1 FROM users WHERE UserID=? AND Password=?", {UID, hashpw(salt, oldp)}).empty()) return js(res, err("Mật khẩu cũ không đúng"), 400);
        if (np.size() < 6) return js(res, err("Mật khẩu mới tối thiểu 6 ký tự"), 400);
        if (np != cf) return js(res, err("Xác nhận mật khẩu mới không khớp"), 400);
        run("UPDATE users SET Password=? WHERE UserID=?", {hashpw(salt, np), UID});
        { lock_guard<mutex> l(mu); codes.erase(u.id); }
        OK; });

    H(Post, "/api/profile/look") { // trang cá nhân: tên hiển thị, ảnh đại diện, ảnh bìa
        NEED(u.id)
        string fn = P(req, "fullname");
        if (fn.size() > 80) return js(res, err("Tên hiển thị quá dài"), 400);
        string av = saveFile(req, "avatar", false), cv = saveFile(req, "cover", false);
        if (av == "!") return js(res, err("Ảnh đại diện phải là jpg, png, gif hoặc webp"), 400);
        if (cv == "!") return js(res, err("Ảnh bìa phải là jpg, png, gif hoặc webp"), 400);
        run("INSERT INTO profiles(UserID,FullName,Avatar,Cover,UpdatedAt) VALUES(?,?,?,?,datetime('now')) ON CONFLICT(UserID) DO UPDATE SET "
            "FullName=excluded.FullName,UpdatedAt=excluded.UpdatedAt,"
            "Avatar=CASE WHEN excluded.Avatar='' THEN profiles.Avatar ELSE excluded.Avatar END,"
            "Cover=CASE WHEN excluded.Cover='' THEN profiles.Cover ELSE excluded.Cover END",
            {UID, fn, av, cv});
        OK; });
    H(Get, "/api/profile/works") { // thư viện trên trang cá nhân: tác phẩm không thi + tác phẩm đã được duyệt (chủ trang thấy tất cả)
        U u = cur(req);
        string id = P(req, "id"), own = (u.id && to_string(u.id) == id) ? "1" : "0";
        js(res, q("SELECT pr.ProductID id,pr.Title title,pr.Image image,pr.Category category,"
                  "COALESCE((SELECT group_concat(c.Name,', ') FROM participations pa JOIN contests c ON c.ContestID=pa.ContestID WHERE pa.ProductID=pr.ProductID "
                  "AND (pa.Status='approved' OR (?='1' AND pa.Status='pending'))),'') contest,"
                  "COALESCE((SELECT MIN(x.ParticipationID) FROM participations x WHERE x.ProductID=pr.ProductID AND x.Status='approved'),0) pid "
                  "FROM products pr WHERE pr.UserID=? AND pr.Status='active' AND (?='1' OR NOT EXISTS(SELECT 1 FROM participations x WHERE x.ProductID=pr.ProductID) "
                  "OR EXISTS(SELECT 1 FROM participations x WHERE x.ProductID=pr.ProductID AND x.Status='approved')) ORDER BY pr.ProductID DESC", {own, id, own})); });
    H(Get, "/api/product") { // chi tiết 1 tác phẩm (theo ProductID, kể cả tác phẩm không tham gia cuộc thi)
        U u = cur(req);
        js(res, q("SELECT pr.ProductID id,pr.Title title,pr.Description descr,pr.Image image,pr.Category category,pr.CreatedAt created,u.UserID uid,u.Username username,"
                  "COALESCE(NULLIF(pf.FullName,''),u.Username) author,COALESCE(pf.Avatar,'') avatar "
                  "FROM products pr JOIN users u ON u.UserID=pr.UserID LEFT JOIN profiles pf ON pf.UserID=u.UserID WHERE pr.ProductID=? AND pr.Status='active' AND " + PVIS,
                  {P(req, "id"), UID})); });
    H(Get, "/api/product/entries") { // các cuộc thi mà tác phẩm đang tham gia
        U u = cur(req);
        js(res, q("SELECT pa.ParticipationID pid,c.Name contest,pa.Status status FROM participations pa JOIN contests c ON c.ContestID=pa.ContestID JOIN products pr ON pr.ProductID=pa.ProductID "
                  "WHERE pa.ProductID=? AND pr.Status='active' AND (pa.Status='approved' OR (pr.UserID=? AND pa.Status IN ('pending','rejected'))) ORDER BY pa.ParticipationID",
                  {P(req, "id"), UID})); });

    // ----- cuộc thi -----
    H(Get, "/api/contests") {
        js(res, q("SELECT c.ContestID id,c.Name title,c.Theme theme,c.Description descr,c.Rules rules,c.Prize prize,c.StartDate start_date,c.EndDate end_date,"
                  "c.VoteStart vote_start,c.VoteEnd vote_end,c.Status status,c.CreatedBy owner,COALESCE(c.Banner,'') banner,"
                  "(SELECT COUNT(*) FROM participations p WHERE p.ContestID=c.ContestID AND p.Status='approved') n FROM contests c ORDER BY c.ContestID DESC")); });
    H(Post, "/api/contests") {
        NEED(STAFF)
        auto v = cform(req);
        if (!cvalid(v)) return js(res, err("Thiếu tên hoặc ngày không hợp lệ"), 400);
        string bn = saveFile(req, "banner", false);
        if (bn == "!") return js(res, err("Banner phải là ảnh jpg, png, gif hoặc webp"), 400);
        v.push_back(UID); v.push_back(bn);
        run("INSERT INTO contests(Name,Theme,Description,Rules,Prize,StartDate,EndDate,VoteStart,VoteEnd,CreatedBy,Banner) VALUES(?,?,?,?,?,?,?,?,?,?,?)", v);
        OK; });
    H(Post, "/api/contests/edit") {
        NEED(STAFF)
        auto v = cform(req);
        if (!cvalid(v)) return js(res, err("Thiếu tên hoặc ngày không hợp lệ"), 400);
        string bn = saveFile(req, "banner", false);
        if (bn == "!") return js(res, err("Banner phải là ảnh jpg, png, gif hoặc webp"), 400);
        v.push_back(P(req, "id")); v.push_back(u.role); v.push_back(UID);
        run("UPDATE contests SET Name=?,Theme=?,Description=?,Rules=?,Prize=?,StartDate=?,EndDate=?,VoteStart=?,VoteEnd=? WHERE ContestID=? AND (?='admin' OR CreatedBy=?)", v);
        if (!bn.empty()) run("UPDATE contests SET Banner=? WHERE ContestID=? AND (?='admin' OR CreatedBy=?)", {bn, P(req, "id"), u.role, UID});
        OK; });
    H(Post, "/api/contests/close") {
        NEED(STAFF)
        run("UPDATE contests SET Status='closed' WHERE ContestID=? AND Status='open' AND (?='admin' OR CreatedBy=?)", {P(req, "id"), u.role, UID});
        OK; });
    H(Post, "/api/contests/delete") {
        NEED(STAFF)
        string c = P(req, "id");
        if (!owns(u, c)) return js(res, err("Không có quyền"), 403);
        for (auto t : {"votes", "results", "reports", "participations"}) run(string("DELETE FROM ") + t + " WHERE ContestID=?", {c});
        run("DELETE FROM contests WHERE ContestID=?", {c});
        OK; });
    H(Post, "/api/contests/publish") { // chốt xếp hạng vào bảng results và công bố
        NEED(STAFF)
        string c = P(req, "id");
        if (!owns(u, c)) return js(res, err("Không có quyền"), 403);
        run("DELETE FROM results WHERE ContestID=?", {c});
        run("INSERT INTO results(ContestID,ProductID,VoteCount,Ranking,PublishedAt) SELECT ContestID,ProductID,vc,RANK() OVER(ORDER BY vc DESC),datetime('now') FROM "
            "(SELECT p.ContestID,p.ProductID,(SELECT COUNT(*) FROM votes v WHERE v.ProductID=p.ProductID AND v.ContestID=p.ContestID AND v.Status='valid') vc "
            "FROM participations p WHERE p.ContestID=? AND p.Status='approved')", {c});
        run("UPDATE contests SET Status='published' WHERE ContestID=?", {c});
        OK; });
    H(Get, "/api/results") {
        js(res, q("SELECT r.Ranking rank,r.VoteCount votes,pr.Title title,pr.Image image,u.Username username,r.PublishedAt published FROM results r "
                  "JOIN products pr ON pr.ProductID=r.ProductID JOIN users u ON u.UserID=pr.UserID WHERE r.ContestID=? ORDER BY r.Ranking", {P(req, "contest")})); });

    // ----- tác phẩm -----
    H(Get, "/api/works") {
        string s = WBASE;
        vector<string> p; string c = P(req, "contest"), k = P(req, "q"), g = P(req, "category"), uid = P(req, "uid");
        if (c != "") { s += " AND pa.ContestID=?"; p.push_back(c); }
        if (uid != "") { s += " AND pr.UserID=?"; p.push_back(uid); }
        if (g != "") { s += " AND pr.Category=?"; p.push_back(g); }
        if (k != "") { s += " AND (pr.Title LIKE ? OR u.Username LIKE ? OR pf.FullName LIKE ?)"; for (int i = 0; i < 3; i++) p.push_back("%" + k + "%"); }
        s += P(req, "sort") == "rank" ? " ORDER BY votes DESC,pr.ProductID" : " ORDER BY pr.ProductID DESC";
        int lim = atoi(P(req, "limit").c_str()); if (lim > 0) s += " LIMIT " + to_string(min(lim, 100));
        js(res, q(s, p)); });
    H(Get, "/api/work") { js(res, q(WBASE + " AND pa.ParticipationID=?", {P(req, "pid")})); });
    H(Get, "/api/works/mine") {
        NEED(u.id)
        js(res, q("SELECT pr.ProductID id,pr.Title title,pr.Description descr,pr.Image image,pr.Category category,pr.CreatedAt created,COALESCE(pa.ContestID,0) contest_id,COALESCE(c.Name,'') contest,"
                  "COALESCE(pa.Status,'') status,COALESCE(pa.Reason,'') reason,"
                  "NOT EXISTS(SELECT 1 FROM participations x WHERE x.ProductID=pr.ProductID AND x.Status='approved' AND (x.ApprovedAt IS NULL OR x.ApprovedAt<datetime('now','-1 day'))) can_edit,"
                  "COALESCE((SELECT datetime(MIN(x.ApprovedAt),'+1 day') FROM participations x WHERE x.ProductID=pr.ProductID AND x.Status='approved'),'') edit_until "
                  "FROM products pr LEFT JOIN participations pa ON pa.ProductID=pr.ProductID LEFT JOIN contests c ON c.ContestID=pa.ContestID "
                  "WHERE pr.UserID=? AND pr.Status='active' ORDER BY pr.ProductID DESC", {UID})); });
    H(Get, "/api/works/pending") { // bài chờ duyệt: admin thấy tất cả, người tổ chức chỉ thấy cuộc thi của mình
        NEED(STAFF)
        string s = "SELECT pa.ParticipationID id,pr.Title title,pr.Description descr,pr.Image image,pr.Category category,pa.SubmittedAt at,COALESCE(NULLIF(pf.FullName,''),u.Username) author,u.Username username,c.Name contest,c.ContestID contest_id "
                   "FROM participations pa JOIN products pr ON pr.ProductID=pa.ProductID JOIN users u ON u.UserID=pr.UserID JOIN contests c ON c.ContestID=pa.ContestID LEFT JOIN profiles pf ON pf.UserID=u.UserID "
                   "WHERE pa.Status='pending' AND pr.Status='active' AND (?='admin' OR c.CreatedBy=?)";
        vector<string> p{u.role, UID};
        if (P(req, "contest") != "") { s += " AND pa.ContestID=?"; p.push_back(P(req, "contest")); }
        js(res, q(s + " ORDER BY pa.SubmittedAt DESC", p)); });
    H(Post, "/api/works") { // đăng tác phẩm mới; contest_id để trống = chỉ đăng lên trang cá nhân, có contest_id = đăng ký tham gia cuộc thi đó
        NEED(u.id)
        string c = P(req, "contest_id"), t = P(req, "title");
        bool inContest = !c.empty() && c != "0";
        if (inContest && u.role != "user") return js(res, err("Tài khoản quản trị viên / ban tổ chức không được đăng tác phẩm tham gia cuộc thi"), 403);
        if (t.empty()) return js(res, err("Thiếu tên tác phẩm"), 400);
        if (inContest && q("SELECT 1 FROM contests c WHERE c.ContestID=? AND " + SUBOK, {c}) == "[]") return js(res, err("Cuộc thi chưa mở hoặc đã hết hạn nộp bài"), 400);
        string img = saveFile(req, "image", true);
        if (img == "") return js(res, err("Chưa chọn file"), 400);
        if (img == "!") return js(res, err("Chỉ nhận jpg, png, gif, webp, mp4, webm"), 400);
        run("INSERT INTO products(UserID,Title,Description,Image,Category,UpdatedAt) VALUES(?,?,?,?,?,datetime('now'))", {UID, t, P(req, "descr"), img, P(req, "category")});
        if (inContest) run("INSERT INTO participations(ContestID,UserID,ProductID) VALUES(?,?,?)", {c, UID, to_string(lastId())});
        OK; });
    H(Post, "/api/participate") { // cho tác phẩm có sẵn tham gia thêm cuộc thi
        NEED(u.id)
        if (u.role != "user") return js(res, err("Tài khoản quản trị viên / ban tổ chức không được tham gia cuộc thi"), 403);
        run("INSERT INTO participations(ContestID,UserID,ProductID) SELECT c.ContestID,?,pr.ProductID FROM contests c, products pr WHERE c.ContestID=? AND " + SUBOK +
            " AND pr.ProductID=? AND pr.UserID=? AND pr.Status='active' AND NOT EXISTS(SELECT 1 FROM participations x WHERE x.ProductID=pr.ProductID AND x.ContestID=c.ContestID)",
            {UID, P(req, "contest_id"), P(req, "product_id"), UID});
        if (changed() == 0) return js(res, err("Không thể tham gia (đã tham gia, hoặc cuộc thi không mở)"), 400);
        OK; });
    H(Post, "/api/works/edit") { // chỉ sửa tên + mô tả chi tiết; chờ duyệt thì sửa thoải mái, đã duyệt thì trong 24 giờ
        NEED(u.id)
        string t = P(req, "title"), id = P(req, "id");
        if (t.empty()) return js(res, err("Tên tác phẩm không được để trống"), 400);
        run("UPDATE products SET Title=?,Description=?,UpdatedAt=datetime('now') WHERE ProductID=? AND UserID=? AND Status='active' AND NOT EXISTS(" + ELOCK + ")",
            {t, P(req, "descr"), id, UID});
        if (changed() == 0) return js(res, err("Không thể sửa: đã quá 24 giờ kể từ khi tác phẩm được duyệt, hoặc không phải của bạn"), 400);
        // gửi lại để duyệt: bài đang chờ/bị từ chối quay về hàng chờ của admin
        run("UPDATE participations SET Status='pending',Reason='',SubmittedAt=datetime('now') WHERE ProductID=? AND Status IN ('pending','rejected')", {id});
        OK; });
    H(Post, "/api/works/delete") {
        NEED(u.id)
        run("UPDATE products SET Status='deleted' WHERE ProductID=? AND UserID=? AND NOT EXISTS(" + LOCKED + ")", {P(req, "id"), UID});
        if (changed() == 0) return js(res, err("Không thể xóa (tác phẩm đang tham gia cuộc thi còn mở quá 24 giờ sau khi được duyệt, hoặc không phải của bạn)"), 400);
        OK; });
    H(Post, "/api/works/review") { // id = ParticipationID
        NEED(STAFF)
        string st = P(req, "action") == "approve" ? "approved" : "rejected";
        run("UPDATE participations SET Status=?,Reason=?,ApprovedAt=CASE WHEN ?='approved' THEN datetime('now') ELSE ApprovedAt END WHERE ParticipationID=? AND Status='pending' AND "
            "(?='admin' OR ContestID IN (SELECT ContestID FROM contests WHERE CreatedBy=?))",
            {st, P(req, "reason"), st, P(req, "id"), u.role, UID});
        OK; });

    H(Post, "/api/works/remove") { // id = ParticipationID; admin / ban tổ chức gỡ tác phẩm khỏi cuộc thi của mình
        NEED(STAFF)
        string why = P(req, "reason"); if (why.empty()) why = "Vi phạm quy định";
        run("UPDATE participations SET Status='removed',Reason=? WHERE ParticipationID=? AND Status IN ('pending','approved','rejected') AND "
            "(?='admin' OR ContestID IN (SELECT ContestID FROM contests WHERE CreatedBy=?))", {why, P(req, "id"), u.role, UID});
        if (changed() == 0) return js(res, err("Không gỡ được tác phẩm (không có quyền hoặc đã bị gỡ)"), 400);
        OK; });

    // ----- bình chọn & báo cáo -----
    H(Post, "/api/vote") { // pid = ParticipationID
        NEED(u.id)
        run("INSERT INTO votes(UserID,ProductID,ContestID) SELECT ?,pa.ProductID,pa.ContestID FROM participations pa JOIN contests c ON c.ContestID=pa.ContestID "
            "JOIN products pr ON pr.ProductID=pa.ProductID WHERE pa.ParticipationID=? AND pa.Status='approved' AND " + VOTEOK + " AND pr.UserID!=?", {UID, P(req, "pid"), UID});
        if (changed() == 0) return js(res, err("Không thể bình chọn (đã bình chọn, ngoài thời gian bình chọn, hoặc là tác phẩm của bạn)"), 400);
        OK; });
    H(Post, "/api/report") {
        NEED(u.id)
        string reason = P(req, "reason"), prod = P(req, "product_id");
        if (reason.empty()) return js(res, err("Hãy nhập lý do báo cáo"), 400);
        if (!prod.empty()) // tác phẩm không tham gia cuộc thi (ContestID = 0)
            run("INSERT INTO reports(ProductID,ContestID,UserID,Reason) SELECT ProductID,0,?,? FROM products WHERE ProductID=? AND Status='active' AND UserID!=?", {UID, reason, prod, UID});
        else // tác phẩm trong cuộc thi (pid = ParticipationID)
            run("INSERT INTO reports(ProductID,ContestID,UserID,Reason) SELECT ProductID,ContestID,?,? FROM participations WHERE ParticipationID=?", {UID, reason, P(req, "pid")});
        if (changed() == 0) return js(res, err("Không tìm thấy tác phẩm để báo cáo"), 400);
        OK; });
    H(Get, "/api/reports") { // admin: tất cả; ban tổ chức: chỉ báo cáo thuộc cuộc thi của mình
        NEED(STAFF)
        js(res, q("SELECT r.ReportID id,r.Reason reason,pr.Title title,pr.Image image,u.Username reporter,r.ContestID contest_id,COALESCE(c.Name,'') contest FROM reports r "
                  "JOIN products pr ON pr.ProductID=r.ProductID JOIN users u ON u.UserID=r.UserID LEFT JOIN contests c ON c.ContestID=r.ContestID "
                  "WHERE r.Status='open' AND (?='admin' OR c.CreatedBy=?) ORDER BY r.ReportID DESC", {u.role, UID})); });
    H(Post, "/api/reports/resolve") { // remove = gỡ tác phẩm khỏi cuộc thi, dismiss = bỏ qua
        NEED(STAFF)
        string id = P(req, "id");
        if (q("SELECT 1 FROM reports r LEFT JOIN contests c ON c.ContestID=r.ContestID WHERE r.ReportID=? AND (?='admin' OR c.CreatedBy=?)", {id, u.role, UID}) == "[]")
            return js(res, err("Không có quyền xử lý báo cáo này"), 403);
        if (P(req, "action") == "remove")
            run("UPDATE participations SET Status='removed',Reason='Vi phạm quy định' WHERE ProductID=(SELECT ProductID FROM reports WHERE ReportID=?) AND ContestID=(SELECT ContestID FROM reports WHERE ReportID=?)", {id, id});
        if (P(req, "action") == "remove") // báo cáo về tác phẩm không thi -> gỡ tác phẩm
            run("UPDATE products SET Status='deleted' WHERE ProductID=(SELECT ProductID FROM reports WHERE ReportID=? AND ContestID=0)", {id});
        run("UPDATE reports SET Status='done' WHERE ReportID=?", {id});
        OK; });
    H(Get, "/api/votes/monitor") { // giám sát bình chọn; admin: tất cả, ban tổ chức: cuộc thi của mình; lọc theo ?contest= và ?product=
        NEED(STAFF)
        string s = "SELECT v.VoteID id,u.Username voter,pr.Title title,COALESCE(c.Name,'') contest,v.CreatedAt at,v.Status status,(u.CreatedAt>datetime('now','-1 day')) newacc FROM votes v "
                   "JOIN users u ON u.UserID=v.UserID JOIN products pr ON pr.ProductID=v.ProductID LEFT JOIN contests c ON c.ContestID=v.ContestID WHERE (?='admin' OR c.CreatedBy=?)";
        vector<string> p{u.role, UID};
        if (P(req, "contest") != "") { s += " AND v.ContestID=?"; p.push_back(P(req, "contest")); }
        if (P(req, "product") != "") { s += " AND v.ProductID=?"; p.push_back(P(req, "product")); }
        js(res, q(s + " ORDER BY v.VoteID DESC LIMIT 500", p)); });
    H(Post, "/api/votes/cancel") {
        NEED(u.role == "admin")
        string s = P(req, "status");
        if (s != "valid" && s != "invalid") return js(res, err("Trạng thái sai"), 400);
        run("UPDATE votes SET Status=? WHERE VoteID=?", {s, P(req, "id")});
        OK; });

    // ----- quản lý người dùng (admin) -----
    H(Get, "/api/users") {
        NEED(u.role == "admin")
        js(res, q("SELECT UserID id,Username username,Email email,Role role,Status status,Warnings warnings,COALESCE(ExpiresAt,'') expires FROM users WHERE Username LIKE ? ORDER BY UserID", {"%" + P(req, "q") + "%"})); });
    H(Post, "/api/users/lock") {
        NEED(u.role == "admin")
        string s = P(req, "status");
        if (s != "active" && s != "locked") return js(res, err("Trạng thái sai"), 400);
        run("UPDATE users SET Status=? WHERE UserID=? AND Role!='admin'", {s, P(req, "id")});
        OK; });
    H(Post, "/api/users/warn") {
        NEED(u.role == "admin")
        run("UPDATE users SET Warnings=Warnings+1 WHERE UserID=? AND Role!='admin'", {P(req, "id")});
        OK; });
    H(Post, "/api/users/role") {
        NEED(u.role == "admin")
        string r = P(req, "role");
        if (r != "user" && r != "organizer") return js(res, err("Quyền sai"), 400);
        run("UPDATE users SET Role=?,ExpiresAt=NULL WHERE UserID=? AND Role!='admin'", {r, P(req, "id")});
        OK; });
    H(Post, "/api/users/delete") {
        NEED(u.role == "admin")
        string id = P(req, "id");
        if (q("SELECT 1 FROM users WHERE UserID=? AND Role!='admin'", {id}) == "[]") return js(res, err("Không xóa được tài khoản này"), 400);
        run("UPDATE participations SET Status='removed',Reason='Tài khoản bị xóa' WHERE UserID=?", {id});
        run("UPDATE products SET Status='deleted' WHERE UserID=?", {id});
        run("DELETE FROM votes WHERE UserID=?", {id});
        run("DELETE FROM profiles WHERE UserID=?", {id});
        run("DELETE FROM users WHERE UserID=?", {id});
        OK; });
    H(Post, "/api/users/temp") { // tài khoản tổ chức tạm thời, tự hết hạn sau N ngày
        NEED(u.role == "admin")
        string n = P(req, "username"), p = P(req, "password");
        int d = atoi(P(req, "days").c_str()); if (d < 1) d = 7;
        if (n.size() < 3 || p.size() < 6 || !run("INSERT INTO users(Username,Password,Role,ExpiresAt,Salt) VALUES(?,?,'organizer',date('now','+" + to_string(d) + " days'),?)", {n, hashpw(n, p), n}))
            return js(res, err("Tên trùng hoặc mật khẩu quá ngắn"), 400);
        OK; });

    svr.set_default_headers({{"Cache-Control", "no-cache"}}); // luôn kiểm tra bản mới của index.html, tránh trình duyệt dùng bản cũ trong cache
    svr.set_payload_max_length(50 * 1024 * 1024);
    svr.set_mount_point("/", "./public");
    svr.set_mount_point("/uploads", "./uploads");
    cout << "Mo trinh duyet: http://localhost:8080  (admin / admin123)\n";
#ifdef _WIN32
    thread([] { this_thread::sleep_for(chrono::milliseconds(500)); system("start http://localhost:8080"); }).detach();
#endif
    svr.listen("127.0.0.1", 8080);
}
