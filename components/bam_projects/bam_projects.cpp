// Phase 2c projects core (schema v23: projects + project_bom_items).

#include "bam_projects.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "bam_storage.h"

using namespace bamauth;

namespace {

const char *kProjectsSelect =
    "SELECT id, name, description, color, status, url, cover_image_filename, target_count, target_parts_count, "
    "target_sets, notes, attachments, tags, due_date, priority, budget, is_template, template_source_id, parent_id, "
    "created_at, updated_at FROM projects";

struct ProjectRow {
  int64_t id = 0, target_count = 0, target_parts_count = 0, target_sets = 0, template_source_id = 0, parent_id = 0;
  double budget = 0.0;
  bool is_template = false;
  bool has_description = false, has_color = false, has_url = false, has_cover = false, has_target_count = false,
       has_target_parts = false, has_target_sets = false, has_notes = false, has_attachments = false, has_tags = false,
       has_due_date = false, has_budget = false, has_template_source = false, has_parent = false;
  std::string name, description, color, status, url, cover, notes, attachments, tags, due_date, priority,
      created_at, updated_at;
};

bool col_has(sqlite3_stmt *st, int i) { return sqlite3_column_type(st, i) != SQLITE_NULL; }
std::string col_text(sqlite3_stmt *st, int i) {
  const unsigned char *t = sqlite3_column_text(st, i);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                      : std::string();
}
void load_project_row(sqlite3_stmt *st, ProjectRow &p) {
  p = ProjectRow{};
  p.id = sqlite3_column_int64(st, 0);
  p.name = col_text(st, 1);
  p.description = col_text(st, 2);
  p.has_description = col_has(st, 2);
  p.color = col_text(st, 3);
  p.has_color = col_has(st, 3);
  p.status = col_text(st, 4);
  p.url = col_text(st, 5);
  p.has_url = col_has(st, 5);
  p.cover = col_text(st, 6);
  p.has_cover = col_has(st, 6);
  p.target_count = sqlite3_column_int64(st, 7);
  p.has_target_count = col_has(st, 7);
  p.target_parts_count = sqlite3_column_int64(st, 8);
  p.has_target_parts = col_has(st, 8);
  p.target_sets = sqlite3_column_int64(st, 9);
  p.has_target_sets = col_has(st, 9);
  p.notes = col_text(st, 10);
  p.has_notes = col_has(st, 10);
  p.attachments = col_text(st, 11);
  p.has_attachments = col_has(st, 11);
  p.tags = col_text(st, 12);
  p.has_tags = col_has(st, 12);
  p.due_date = col_text(st, 13);
  p.has_due_date = col_has(st, 13);
  p.priority = col_text(st, 14);
  p.budget = sqlite3_column_double(st, 15);
  p.has_budget = col_has(st, 15);
  p.is_template = sqlite3_column_int(st, 16) != 0;
  p.template_source_id = sqlite3_column_int64(st, 17);
  p.has_template_source = col_has(st, 17);
  p.parent_id = sqlite3_column_int64(st, 18);
  p.has_parent = col_has(st, 18);
  p.created_at = col_text(st, 19);
  p.updated_at = col_text(st, 20);
}

bool fetch_project_locked(sqlite3 *db, int64_t id, ProjectRow *out) {
  const std::string sql = std::string(kProjectsSelect) + " WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_project_row(st, *out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *status_error(int code, const char *detail, int *status) {
  if (status != nullptr) *status = code;
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "detail", detail);
  return o;
}

void add_nullable_str(cJSON *o, const char *key, bool has, const std::string &v) {
  if (has) cJSON_AddStringToObject(o, key, v.c_str()); else cJSON_AddNullToObject(o, key);
}
void add_nullable_num(cJSON *o, const char *key, bool has, double v) {
  if (has) cJSON_AddNumberToObject(o, key, v); else cJSON_AddNullToObject(o, key);
}
void add_nullable_int(cJSON *o, const char *key, bool has, int64_t v) {
  if (has) cJSON_AddNumberToObject(o, key, static_cast<double>(v)); else cJSON_AddNullToObject(o, key);
}

void bind_opt_text(sqlite3_stmt *st, int idx, bool has, const std::string &v) {
  if (has) sqlite3_bind_text(st, idx, v.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, idx);
}
void bind_opt_int(sqlite3_stmt *st, int idx, bool has, int64_t v) {
  if (has) sqlite3_bind_int64(st, idx, v); else sqlite3_bind_null(st, idx);
}

const cJSON *field(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
bool json_is_int(const cJSON *it) {
  return it != nullptr && cJSON_IsNumber(it) && std::isfinite(it->valuedouble) &&
         std::floor(it->valuedouble) == it->valuedouble && std::fabs(it->valuedouble) <= 9.0e15;
}

bool parse_opt_str(const cJSON *body, const char *key, bool *has, std::string *out) {
  const cJSON *it = field(body, key);
  if (it == nullptr || cJSON_IsNull(it)) {
    *has = false;
    out->clear();
    return true;
  }
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  *has = true;
  *out = it->valuestring;
  return true;
}

bool parse_opt_int(const cJSON *body, const char *key, bool *has, int64_t *out) {
  const cJSON *it = field(body, key);
  if (it == nullptr || cJSON_IsNull(it)) {
    *has = false;
    *out = 0;
    return true;
  }
  if (!json_is_int(it)) return false;
  *has = true;
  *out = static_cast<int64_t>(it->valuedouble);
  return true;
}

bool parse_opt_double(const cJSON *body, const char *key, bool *has, double *out) {
  const cJSON *it = field(body, key);
  if (it == nullptr || cJSON_IsNull(it)) {
    *has = false;
    *out = 0.0;
    return true;
  }
  if (!cJSON_IsNumber(it)) return false;
  *has = true;
  *out = it->valuedouble;
  return true;
}

bool parse_url_json(const cJSON *it, bool *has, std::string *out) {
  *has = false;
  out->clear();
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string trimmed = trim_copy(it->valuestring);
  if (trimmed.empty()) return true;
  std::string lower = trimmed;
  for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0) return false;
  *has = true;
  *out = trimmed;
  return true;
}

bool parse_due_date(const std::string &raw, std::string *out) {
  const std::string s = trim_copy(raw);
  if (s.size() < 19) return false;
  if (s[4] != '-' || s[7] != '-' || s[13] != ':' || s[16] != ':') return false;
  if (s[10] != 'T' && s[10] != 't' && s[10] != ' ') return false;
  auto digits = [&s](size_t pos, size_t n, int *v) -> bool {
    int x = 0;
    for (size_t i = 0; i < n; i++) {
      const char c = s[pos + i];
      if (c < '0' || c > '9') return false;
      x = x * 10 + (c - '0');
    }
    *v = x;
    return true;
  };
  int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0;
  if (!digits(0, 4, &y) || !digits(5, 2, &mo) || !digits(8, 2, &d) || !digits(11, 2, &hh) ||
      !digits(14, 2, &mi) || !digits(17, 2, &ss)) {
    return false;
  }
  if (mo < 1 || mo > 12 || d < 1 || hh > 23 || mi > 59 || ss > 59) return false;
  static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int max_day = mdays[mo - 1];
  if (mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) max_day = 29;
  if (d > max_day) return false;
  if (s.size() > 19) {
    const char t = s[19];
    if (t != '.' && t != 'Z' && t != 'z' && t != '+' && t != '-' && t != ' ') return false;
  }
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, hh, mi, ss);
  *out = buf;
  return true;
}

bool is_priority(const std::string &v) {
  return v == "low" || v == "normal" || v == "high" || v == "urgent";
}
bool is_status(const std::string &v) { return v == "active" || v == "completed" || v == "archived"; }

double round_to(double v, int digits) {
  const double factor = digits == 1 ? 10.0 : digits == 2 ? 100.0 : digits == 3 ? 1000.0 : 1.0;
  return std::round(v * factor) / factor;
}

struct ProjectTotals {
  double total_runs = 0, total_items = 0, completed_items = 0, failed_runs = 0, total_time_seconds = 0,
         total_filament_grams = 0, filament_cost = 0, energy_kwh = 0, energy_cost = 0, wear_cost = 0,
         queued_prints = 0, in_progress_prints = 0, bom_total_items = 0, bom_completed_items = 0, bom_cost = 0;
};

ProjectTotals add_totals(const ProjectTotals &a, const ProjectTotals &b) {
  ProjectTotals r;
  r.total_runs = a.total_runs + b.total_runs;
  r.total_items = a.total_items + b.total_items;
  r.completed_items = a.completed_items + b.completed_items;
  r.failed_runs = a.failed_runs + b.failed_runs;
  r.total_time_seconds = a.total_time_seconds + b.total_time_seconds;
  r.total_filament_grams = a.total_filament_grams + b.total_filament_grams;
  r.filament_cost = a.filament_cost + b.filament_cost;
  r.energy_kwh = a.energy_kwh + b.energy_kwh;
  r.energy_cost = a.energy_cost + b.energy_cost;
  r.wear_cost = a.wear_cost + b.wear_cost;
  r.queued_prints = a.queued_prints + b.queued_prints;
  r.in_progress_prints = a.in_progress_prints + b.in_progress_prints;
  r.bom_total_items = a.bom_total_items + b.bom_total_items;
  r.bom_completed_items = a.bom_completed_items + b.bom_completed_items;
  r.bom_cost = a.bom_cost + b.bom_cost;
  return r;
}

void load_totals_locked(sqlite3 *db, int64_t project_id, ProjectTotals *t) {
  *t = ProjectTotals{};
  sqlite3_stmt *st = nullptr;
  const char *run_sql =
      "SELECT COUNT(e.id), COALESCE(SUM(a.quantity), 0), "
      "COALESCE(SUM(CASE WHEN e.status = 'completed' AND (e.user_verdict IS NULL OR e.user_verdict != 'reject') "
      "THEN a.quantity ELSE 0 END), 0), "
      "COALESCE(SUM(CASE WHEN e.status IN ('failed','aborted','cancelled','stopped') THEN 1 ELSE 0 END), 0), "
      "COALESCE(SUM(e.duration_seconds), 0), COALESCE(SUM(e.filament_used_grams), 0), "
      "COALESCE(SUM(e.cost), 0), COALESCE(SUM(e.energy_kwh), 0), COALESCE(SUM(e.energy_cost), 0), "
      "COALESCE(SUM(e.wear_cost), 0) "
      "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
      "WHERE a.project_id = ?1 AND a.deleted_at IS NULL;";
  if (sqlite3_prepare_v2(db, run_sql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, project_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      t->total_runs = sqlite3_column_double(st, 0);
      t->total_items = sqlite3_column_double(st, 1);
      t->completed_items = sqlite3_column_double(st, 2);
      t->failed_runs = sqlite3_column_double(st, 3);
      t->total_time_seconds = sqlite3_column_double(st, 4);
      t->total_filament_grams = sqlite3_column_double(st, 5);
      t->filament_cost = sqlite3_column_double(st, 6);
      t->energy_kwh = sqlite3_column_double(st, 7);
      t->energy_cost = sqlite3_column_double(st, 8);
      t->wear_cost = sqlite3_column_double(st, 9);
    }
    sqlite3_finalize(st);
  }
  st = nullptr;
  const char *queue_sql =
      "SELECT COALESCE(SUM(CASE WHEN status = 'pending' THEN 1 ELSE 0 END), 0), "
      "COALESCE(SUM(CASE WHEN status = 'printing' THEN 1 ELSE 0 END), 0) "
      "FROM print_queue WHERE project_id = ?1;";
  if (sqlite3_prepare_v2(db, queue_sql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, project_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      t->queued_prints = sqlite3_column_double(st, 0);
      t->in_progress_prints = sqlite3_column_double(st, 1);
    }
    sqlite3_finalize(st);
  }
  st = nullptr;
  const char *bom_sql =
      "SELECT COUNT(*), COALESCE(SUM(CASE WHEN quantity_acquired >= quantity_needed THEN 1 ELSE 0 END), 0), "
      "COALESCE(SUM(CASE WHEN unit_price IS NOT NULL THEN unit_price * quantity_needed ELSE 0 END), 0) "
      "FROM project_bom_items WHERE project_id = ?1;";
  if (sqlite3_prepare_v2(db, bom_sql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, project_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      t->bom_total_items = sqlite3_column_double(st, 0);
      t->bom_completed_items = sqlite3_column_double(st, 1);
      t->bom_cost = sqlite3_column_double(st, 2);
    }
    sqlite3_finalize(st);
  }
}

struct StatsValues {
  double total_archives = 0, total_items = 0, completed_prints = 0, failed_prints = 0, queued_prints = 0,
         in_progress_prints = 0, total_print_time_hours = 0, total_filament_grams = 0, estimated_cost = 0,
         total_energy_kwh = 0, total_energy_cost = 0, total_wear_cost = 0, bom_total_items = 0,
         bom_completed_items = 0, bom_cost = 0;
  bool has_progress = false, has_parts_progress = false, has_remaining_prints = false, has_remaining_parts = false;
  double progress_percent = 0, parts_progress_percent = 0, remaining_prints = 0, remaining_parts = 0;
};

StatsValues stats_from_totals(const ProjectTotals &t, bool has_tc, int64_t tc, bool has_tpc, int64_t tpc) {
  StatsValues s;
  s.total_archives = t.total_runs;
  s.total_items = t.total_items;
  s.completed_prints = t.completed_items;
  s.failed_prints = t.failed_runs;
  s.queued_prints = t.queued_prints;
  s.in_progress_prints = t.in_progress_prints;
  s.total_print_time_hours = round_to(t.total_time_seconds / 3600.0, 2);
  s.total_filament_grams = round_to(t.total_filament_grams, 2);
  if (has_tc && tc > 0) {
    s.has_progress = true;
    s.progress_percent = round_to((t.total_runs / static_cast<double>(tc)) * 100.0, 1);
    s.has_remaining_prints = true;
    s.remaining_prints = std::max(0.0, static_cast<double>(tc) - t.total_runs);
  }
  if (has_tpc && tpc > 0) {
    s.has_parts_progress = true;
    s.parts_progress_percent = round_to((t.completed_items / static_cast<double>(tpc)) * 100.0, 1);
    s.has_remaining_parts = true;
    s.remaining_parts = std::max(0.0, static_cast<double>(tpc) - t.completed_items);
  }
  s.estimated_cost = round_to(t.filament_cost, 2);
  s.total_energy_kwh = round_to(t.energy_kwh, 3);
  s.total_energy_cost = round_to(t.energy_cost, 3);
  s.total_wear_cost = round_to(t.wear_cost, 3);
  s.bom_total_items = t.bom_total_items;
  s.bom_completed_items = t.bom_completed_items;
  s.bom_cost = round_to(t.bom_cost, 2);
  return s;
}

cJSON *stats_json(const StatsValues &s) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "total_archives", s.total_archives);
  cJSON_AddNumberToObject(o, "total_items", s.total_items);
  cJSON_AddNumberToObject(o, "completed_prints", s.completed_prints);
  cJSON_AddNumberToObject(o, "failed_prints", s.failed_prints);
  cJSON_AddNumberToObject(o, "queued_prints", s.queued_prints);
  cJSON_AddNumberToObject(o, "in_progress_prints", s.in_progress_prints);
  cJSON_AddNumberToObject(o, "total_print_time_hours", s.total_print_time_hours);
  cJSON_AddNumberToObject(o, "total_filament_grams", s.total_filament_grams);
  add_nullable_num(o, "progress_percent", s.has_progress, s.progress_percent);
  add_nullable_num(o, "parts_progress_percent", s.has_parts_progress, s.parts_progress_percent);
  cJSON_AddNumberToObject(o, "estimated_cost", s.estimated_cost);
  cJSON_AddNumberToObject(o, "total_energy_kwh", s.total_energy_kwh);
  cJSON_AddNumberToObject(o, "total_energy_cost", s.total_energy_cost);
  cJSON_AddNumberToObject(o, "total_wear_cost", s.total_wear_cost);
  add_nullable_num(o, "remaining_prints", s.has_remaining_prints, s.remaining_prints);
  add_nullable_num(o, "remaining_parts", s.has_remaining_parts, s.remaining_parts);
  cJSON_AddNumberToObject(o, "bom_total_items", s.bom_total_items);
  cJSON_AddNumberToObject(o, "bom_completed_items", s.bom_completed_items);
  cJSON_AddNumberToObject(o, "bom_cost", s.bom_cost);
  return o;
}

struct ProjectNode {
  int64_t id = 0, parent_id = 0, target_count = 0, target_parts_count = 0;
  bool has_parent = false, has_target_count = false, has_target_parts = false, has_color = false;
  std::string name, color, status;
};

void load_project_nodes_locked(sqlite3 *db, std::map<int64_t, ProjectNode> *by_id,
                               std::map<int64_t, std::vector<int64_t>> *children) {
  by_id->clear();
  children->clear();
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT id, parent_id, name, color, status, target_count, target_parts_count FROM projects "
                    "ORDER BY id;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
  while (sqlite3_step(st) == SQLITE_ROW) {
    ProjectNode n;
    n.id = sqlite3_column_int64(st, 0);
    n.has_parent = col_has(st, 1);
    n.parent_id = sqlite3_column_int64(st, 1);
    n.name = col_text(st, 2);
    n.has_color = col_has(st, 3);
    n.color = col_text(st, 3);
    n.status = col_text(st, 4);
    n.has_target_count = col_has(st, 5);
    n.target_count = sqlite3_column_int64(st, 5);
    n.has_target_parts = col_has(st, 6);
    n.target_parts_count = sqlite3_column_int64(st, 6);
    (*by_id)[n.id] = n;
    if (n.has_parent) (*children)[n.parent_id].push_back(n.id);
  }
  sqlite3_finalize(st);
}

std::vector<int64_t> descendants_of(const std::map<int64_t, std::vector<int64_t>> &children, int64_t root_id) {
  std::vector<int64_t> found;
  std::set<int64_t> seen;
  seen.insert(root_id);
  std::vector<int64_t> stack;
  stack.push_back(root_id);
  while (!stack.empty()) {
    const int64_t cur = stack.back();
    stack.pop_back();
    const auto it = children.find(cur);
    if (it == children.end()) continue;
    for (const int64_t child : it->second) {
      if (seen.count(child) != 0) continue;
      seen.insert(child);
      found.push_back(child);
      stack.push_back(child);
    }
  }
  return found;
}

struct StatsTargets {
  bool has_tc = false, has_tpc = false;
  int64_t tc = 0, tpc = 0;
};

StatsValues branch_stats_locked(sqlite3 *db, const std::map<int64_t, ProjectNode> &by_id,
                                const std::vector<int64_t> &branch_ids) {
  ProjectTotals sum;
  int64_t tc = 0, tpc = 0;
  for (const int64_t pid : branch_ids) {
    ProjectTotals t;
    load_totals_locked(db, pid, &t);
    sum = add_totals(sum, t);
    const auto node = by_id.find(pid);
    if (node != by_id.end()) {
      if (node->second.has_target_count) tc += node->second.target_count;
      if (node->second.has_target_parts) tpc += node->second.target_parts_count;
    }
  }
  return stats_from_totals(sum, tc != 0, tc, tpc != 0, tpc);
}

void compute_subtree_locked(sqlite3 *db, int64_t root_id, int *descendant_count, bool *has_rollup,
                            StatsValues *rollup, cJSON **children_out) {
  *descendant_count = 0;
  *has_rollup = false;
  *rollup = StatsValues{};
  std::map<int64_t, ProjectNode> by_id;
  std::map<int64_t, std::vector<int64_t>> children;
  load_project_nodes_locked(db, &by_id, &children);
  const std::vector<int64_t> descendants = descendants_of(children, root_id);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) {
    if (children_out != nullptr) *children_out = nullptr;
    return;
  }
  if (descendants.empty()) {
    if (children_out != nullptr) *children_out = arr; else cJSON_Delete(arr);
    return;
  }
  *descendant_count = static_cast<int>(descendants.size());
  *has_rollup = true;
  std::vector<int64_t> root_branch;
  root_branch.push_back(root_id);
  root_branch.insert(root_branch.end(), descendants.begin(), descendants.end());
  *rollup = branch_stats_locked(db, by_id, root_branch);

  std::vector<int64_t> direct;
  const auto ch = children.find(root_id);
  if (ch != children.end()) direct = ch->second;
  std::sort(direct.begin(), direct.end(), [&by_id](int64_t a, int64_t b) {
    const auto ia = by_id.find(a);
    const auto ib = by_id.find(b);
    const std::string &na = ia != by_id.end() ? ia->second.name : std::string();
    const std::string &nb = ib != by_id.end() ? ib->second.name : std::string();
    return na < nb;
  });
  for (const int64_t cid : direct) {
    const auto node = by_id.find(cid);
    if (node == by_id.end()) continue;
    std::vector<int64_t> branch_ids;
    branch_ids.push_back(cid);
    const std::vector<int64_t> sub = descendants_of(children, cid);
    branch_ids.insert(branch_ids.end(), sub.begin(), sub.end());
    const StatsValues cs = branch_stats_locked(db, by_id, branch_ids);
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) continue;
    cJSON_AddNumberToObject(o, "id", static_cast<double>(cid));
    cJSON_AddStringToObject(o, "name", node->second.name.c_str());
    add_nullable_str(o, "color", node->second.has_color, node->second.color);
    cJSON_AddStringToObject(o, "status", node->second.status.c_str());
    add_nullable_num(o, "progress_percent", cs.has_progress, cs.progress_percent);
    cJSON_AddNumberToObject(o, "descendant_count", static_cast<double>(sub.size()));
    cJSON_AddNumberToObject(o, "total_archives", cs.total_archives);
    cJSON_AddNumberToObject(o, "completed_prints", cs.completed_prints);
    cJSON_AddNumberToObject(o, "total_print_time_hours", cs.total_print_time_hours);
    cJSON_AddNumberToObject(o, "total_filament_grams", cs.total_filament_grams);
    cJSON_AddNumberToObject(o, "total_cost",
                            round_to(cs.estimated_cost + cs.total_energy_cost + cs.total_wear_cost + cs.bom_cost, 2));
    cJSON_AddItemToArray(arr, o);
  }
  if (children_out != nullptr) *children_out = arr; else cJSON_Delete(arr);
}

cJSON *full_json_locked(sqlite3 *db, const ProjectRow &p) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  std::string parent_name;
  bool has_parent_name = false;
  if (p.has_parent && p.parent_id > 0) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT name FROM projects WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, p.parent_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
        parent_name = col_text(st, 0);
        has_parent_name = true;
      }
      sqlite3_finalize(st);
    }
  }
  ProjectTotals totals;
  load_totals_locked(db, p.id, &totals);
  const StatsValues stats = stats_from_totals(totals, p.has_target_count, p.target_count, p.has_target_parts,
                                              p.target_parts_count);
  int descendant_count = 0;
  bool has_rollup = false;
  StatsValues rollup;
  cJSON *children = nullptr;
  compute_subtree_locked(db, p.id, &descendant_count, &has_rollup, &rollup, &children);

  cJSON_AddNumberToObject(o, "id", static_cast<double>(p.id));
  cJSON_AddStringToObject(o, "name", p.name.c_str());
  add_nullable_str(o, "description", p.has_description, p.description);
  add_nullable_str(o, "color", p.has_color, p.color);
  cJSON_AddStringToObject(o, "status", p.status.c_str());
  add_nullable_int(o, "target_count", p.has_target_count, p.target_count);
  add_nullable_int(o, "target_parts_count", p.has_target_parts, p.target_parts_count);
  add_nullable_int(o, "target_sets", p.has_target_sets, p.target_sets);
  add_nullable_str(o, "notes", p.has_notes, p.notes);
  cJSON *att = nullptr;
  if (p.has_attachments && !p.attachments.empty()) {
    att = cJSON_ParseWithLength(p.attachments.data(), p.attachments.size());
    if (att != nullptr && !cJSON_IsArray(att)) {
      cJSON_Delete(att);
      att = nullptr;
    }
  }
  if (att != nullptr) cJSON_AddItemToObject(o, "attachments", att);
  else cJSON_AddNullToObject(o, "attachments");
  add_nullable_str(o, "tags", p.has_tags, p.tags);
  if (p.has_due_date && !p.due_date.empty()) cJSON_AddStringToObject(o, "due_date", to_iso_datetime(p.due_date).c_str());
  else cJSON_AddNullToObject(o, "due_date");
  cJSON_AddStringToObject(o, "priority", p.priority.c_str());
  add_nullable_num(o, "budget", p.has_budget, p.budget);
  cJSON_AddBoolToObject(o, "is_template", p.is_template);
  add_nullable_int(o, "template_source_id", p.has_template_source, p.template_source_id);
  add_nullable_int(o, "parent_id", p.has_parent, p.parent_id);
  add_nullable_str(o, "parent_name", has_parent_name, parent_name);
  if (children != nullptr) cJSON_AddItemToObject(o, "children", children);
  else cJSON_AddItemToObject(o, "children", cJSON_CreateArray());
  cJSON_AddNumberToObject(o, "descendant_count", descendant_count);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(p.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(p.updated_at).c_str());
  cJSON *stats_o = stats_json(stats);
  if (stats_o != nullptr) cJSON_AddItemToObject(o, "stats", stats_o);
  if (has_rollup) {
    cJSON *rollup_o = stats_json(rollup);
    if (rollup_o != nullptr) cJSON_AddItemToObject(o, "rollup_stats", rollup_o);
  } else {
    cJSON_AddNullToObject(o, "rollup_stats");
  }
  add_nullable_str(o, "url", p.has_url, p.url);
  add_nullable_str(o, "cover_image_filename", p.has_cover, p.cover);
  return o;
}

cJSON *previews_json_locked(sqlite3 *db, int64_t project_id, const bam_projects_actor_t *actor) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return arr;
  bool include = true;
  bool owner_filter = false;
  int64_t owner_id = 0;
  if (actor != nullptr && actor->auth_enabled) {
    if (actor->archives_read_all) {
      include = true;
    } else if (actor->archives_read_own && actor->user_id > 0) {
      include = true;
      owner_filter = true;
      owner_id = actor->user_id;
    } else {
      include = false;
    }
  }
  if (!include) return arr;
  std::string sql = "SELECT id, print_name, thumbnail_path, status, filament_type, filament_color FROM print_archives "
                    "WHERE project_id = ?1 AND deleted_at IS NULL";
  if (owner_filter) sql += " AND created_by_id = ?2";
  sql += " ORDER BY created_at DESC, id DESC LIMIT 6;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return arr;
  sqlite3_bind_int64(st, 1, project_id);
  if (owner_filter) sqlite3_bind_int64(st, 2, owner_id);
  while (sqlite3_step(st) == SQLITE_ROW) {
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) continue;
    cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
    add_nullable_str(o, "print_name", col_has(st, 1), col_text(st, 1));
    add_nullable_str(o, "thumbnail_path", col_has(st, 2), col_text(st, 2));
    add_nullable_str(o, "status", col_has(st, 3), col_text(st, 3));
    add_nullable_str(o, "filament_type", col_has(st, 4), col_text(st, 4));
    add_nullable_str(o, "filament_color", col_has(st, 5), col_text(st, 5));
    cJSON_AddItemToArray(arr, o);
  }
  sqlite3_finalize(st);
  return arr;
}

cJSON *list_item_locked(sqlite3 *db, const ProjectRow &p, const bam_projects_actor_t *actor) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  double archive_count = 0, total_items = 0, completed_count = 0, failed_count = 0;
  sqlite3_stmt *st = nullptr;
  const char *qsql =
      "SELECT COUNT(e.id), COALESCE(SUM(a.quantity), 0), "
      "COALESCE(SUM(CASE WHEN e.status = 'completed' AND (e.user_verdict IS NULL OR e.user_verdict != 'reject') "
      "THEN a.quantity ELSE 0 END), 0), "
      "COALESCE(SUM(CASE WHEN e.status IN ('failed','aborted','cancelled','stopped') THEN 1 ELSE 0 END), 0) "
      "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
      "WHERE a.project_id = ?1 AND a.deleted_at IS NULL;";
  if (sqlite3_prepare_v2(db, qsql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, p.id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      archive_count = sqlite3_column_double(st, 0);
      total_items = sqlite3_column_double(st, 1);
      completed_count = sqlite3_column_double(st, 2);
      failed_count = sqlite3_column_double(st, 3);
    }
    sqlite3_finalize(st);
  }
  double queue_count = 0, child_count = 0;
  st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM print_queue WHERE project_id = ?1 AND status IN ('pending','printing');",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, p.id);
    if (sqlite3_step(st) == SQLITE_ROW) queue_count = sqlite3_column_double(st, 0);
    sqlite3_finalize(st);
  }
  st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM projects WHERE parent_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, p.id);
    if (sqlite3_step(st) == SQLITE_ROW) child_count = sqlite3_column_double(st, 0);
    sqlite3_finalize(st);
  }
  double progress = 0;
  bool has_progress = false;
  if (p.has_target_count && p.target_count > 0) {
    has_progress = true;
    progress = round_to((archive_count / static_cast<double>(p.target_count)) * 100.0, 1);
  }
  cJSON_AddNumberToObject(o, "id", static_cast<double>(p.id));
  cJSON_AddStringToObject(o, "name", p.name.c_str());
  add_nullable_str(o, "description", p.has_description, p.description);
  add_nullable_str(o, "color", p.has_color, p.color);
  cJSON_AddStringToObject(o, "status", p.status.c_str());
  add_nullable_int(o, "target_count", p.has_target_count, p.target_count);
  add_nullable_int(o, "target_parts_count", p.has_target_parts, p.target_parts_count);
  add_nullable_int(o, "target_sets", p.has_target_sets, p.target_sets);
  add_nullable_num(o, "budget", p.has_budget, p.budget);
  add_nullable_str(o, "tags", p.has_tags, p.tags);
  if (p.has_due_date && !p.due_date.empty()) cJSON_AddStringToObject(o, "due_date", to_iso_datetime(p.due_date).c_str());
  else cJSON_AddNullToObject(o, "due_date");
  cJSON_AddStringToObject(o, "priority", p.priority.c_str());
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(p.created_at).c_str());
  cJSON_AddNumberToObject(o, "archive_count", archive_count);
  cJSON_AddNumberToObject(o, "total_items", total_items);
  cJSON_AddNumberToObject(o, "completed_count", completed_count);
  cJSON_AddNumberToObject(o, "failed_count", failed_count);
  cJSON_AddNumberToObject(o, "queue_count", queue_count);
  add_nullable_num(o, "progress_percent", has_progress, progress);
  add_nullable_int(o, "parent_id", p.has_parent, p.parent_id);
  cJSON_AddNumberToObject(o, "child_count", child_count);
  cJSON *previews = previews_json_locked(db, p.id, actor);
  if (previews != nullptr) cJSON_AddItemToObject(o, "archives", previews);
  else cJSON_AddItemToObject(o, "archives", cJSON_CreateArray());
  add_nullable_str(o, "url", p.has_url, p.url);
  add_nullable_str(o, "cover_image_filename", p.has_cover, p.cover);
  return o;
}

}  // namespace

esp_err_t bam_projects_init(const char *data_dir) {
  (void)data_dir;
  if (bam_storage_db() == nullptr) return ESP_ERR_INVALID_STATE;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS projects ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(255) NOT NULL, description TEXT, color VARCHAR(20), "
      "status VARCHAR(20) NOT NULL DEFAULT 'active', url VARCHAR(2048), cover_image_filename VARCHAR(255), "
      "target_count INTEGER, target_parts_count INTEGER, target_sets INTEGER, notes TEXT, attachments TEXT, "
      "tags TEXT, due_date DATETIME, priority VARCHAR(20) NOT NULL DEFAULT 'normal', budget REAL, "
      "is_template BOOLEAN NOT NULL DEFAULT 0, template_source_id INTEGER, parent_id INTEGER REFERENCES projects (id), "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_projects_parent_id ON projects (parent_id);",
      "CREATE TABLE IF NOT EXISTS project_bom_items ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "project_id INTEGER NOT NULL REFERENCES projects (id) ON DELETE CASCADE, name VARCHAR(255) NOT NULL, "
      "quantity_needed INTEGER NOT NULL DEFAULT 1, quantity_acquired INTEGER NOT NULL DEFAULT 0, unit_price REAL, "
      "sourcing_url VARCHAR(512), archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL, "
      "stl_filename VARCHAR(255), remarks TEXT, sort_order INTEGER NOT NULL DEFAULT 0, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_project_bom_items_project_id ON project_bom_items (project_id);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '23') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 23 THEN '23' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) return ESP_FAIL;
  }
  return ESP_OK;
}

cJSON *bam_projects_list_json(const char *status_filter, const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  const bool filter = status_filter != nullptr && status_filter[0] != '\0';
  const std::string sql = std::string(kProjectsSelect) + (filter ? " WHERE status = ?1" : "") +
                          " ORDER BY updated_at DESC, id DESC;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Projects query failed", status);
  }
  if (filter) sqlite3_bind_text(st, 1, status_filter, -1, SQLITE_TRANSIENT);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) {
    sqlite3_finalize(st);
    return status_error(500, "out of memory", status);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    ProjectRow p;
    load_project_row(st, p);
    cJSON *item = list_item_locked(db, p, actor);
    if (item != nullptr) cJSON_AddItemToArray(arr, item);
  }
  sqlite3_finalize(st);
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_projects_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = field(body, "name");
  if (name_j == nullptr || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  ProjectRow p;
  p.name = name_j->valuestring;
  p.status = "active";
  p.priority = "normal";
  if (!parse_opt_str(body, "description", &p.has_description, &p.description) ||
      !parse_opt_str(body, "color", &p.has_color, &p.color) ||
      !parse_opt_str(body, "notes", &p.has_notes, &p.notes) ||
      !parse_opt_str(body, "tags", &p.has_tags, &p.tags) ||
      !parse_opt_int(body, "target_count", &p.has_target_count, &p.target_count) ||
      !parse_opt_int(body, "target_parts_count", &p.has_target_parts, &p.target_parts_count) ||
      !parse_opt_int(body, "target_sets", &p.has_target_sets, &p.target_sets) ||
      !parse_opt_int(body, "parent_id", &p.has_parent, &p.parent_id) ||
      !parse_opt_double(body, "budget", &p.has_budget, &p.budget)) {
    return status_error(422, "Invalid request", status);
  }
  const cJSON *pri = field(body, "priority");
  if (pri != nullptr) {
    if (!cJSON_IsString(pri) || pri->valuestring == nullptr) return status_error(422, "Invalid request", status);
    p.priority = pri->valuestring;
  }
  if (!is_priority(p.priority)) return status_error(400, "Invalid priority", status);
  const cJSON *due = field(body, "due_date");
  if (due != nullptr && !cJSON_IsNull(due)) {
    if (!cJSON_IsString(due) || due->valuestring == nullptr || !parse_due_date(due->valuestring, &p.due_date)) {
      return status_error(422, "Invalid request", status);
    }
    p.has_due_date = true;
  }
  bool url_has = false;
  std::string url_val;
  if (!parse_url_json(field(body, "url"), &url_has, &url_val)) {
    return status_error(422, "Invalid request", status);
  }
  p.has_url = url_has;
  p.url = url_val;
  if (p.has_parent && p.parent_id == 0) p.has_parent = false;

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  if (p.has_parent) {
    ProjectRow parent;
    if (!fetch_project_locked(db, p.parent_id, &parent)) {
      return status_error(400, "Parent project not found", status);
    }
  }
  const char *sql =
      "INSERT INTO projects (name, description, color, status, url, target_count, target_parts_count, target_sets, "
      "notes, tags, due_date, priority, budget, parent_id, created_at, updated_at) "
      "VALUES (?1, ?2, ?3, 'active', ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Project creation failed", status);
  }
  sqlite3_bind_text(st, 1, p.name.c_str(), -1, SQLITE_TRANSIENT);
  bind_opt_text(st, 2, p.has_description, p.description);
  bind_opt_text(st, 3, p.has_color, p.color);
  bind_opt_text(st, 4, p.has_url, p.url);
  bind_opt_int(st, 5, p.has_target_count, p.target_count);
  bind_opt_int(st, 6, p.has_target_parts, p.target_parts_count);
  bind_opt_int(st, 7, p.has_target_sets, p.target_sets);
  bind_opt_text(st, 8, p.has_notes, p.notes);
  bind_opt_text(st, 9, p.has_tags, p.tags);
  bind_opt_text(st, 10, p.has_due_date, p.due_date);
  sqlite3_bind_text(st, 11, p.priority.c_str(), -1, SQLITE_TRANSIENT);
  if (p.has_budget) sqlite3_bind_double(st, 12, p.budget); else sqlite3_bind_null(st, 12);
  bind_opt_int(st, 13, p.has_parent, p.parent_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Project creation failed", status);
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  ProjectRow fresh;
  if (!fetch_project_locked(db, new_id, &fresh)) return status_error(500, "Project creation failed", status);
  cJSON *resp = full_json_locked(db, fresh);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_get_json(int64_t project_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow p;
  if (!fetch_project_locked(db, project_id, &p)) return status_error(404, "Project not found", status);
  cJSON *resp = full_json_locked(db, p);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_update_json(int64_t project_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  // Type validation runs before the row lookup, mirroring FastAPI/Pydantic.
  bool has_name = false, has_desc = false, has_color = false, has_status = false, has_notes = false,
       has_priority = false, has_tags = false, has_due = false, has_tc = false, has_tpc = false, has_ts = false,
       has_parent = false, has_budget = false, url_present = false;
  bool url_non_null = false;
  std::string name, desc, color, status_val, notes, priority, tags, due, url_val;
  int64_t tc = 0, tpc = 0, ts = 0, parent_id = 0;
  double budget = 0.0;
  const cJSON *it = nullptr;
  it = field(body, "name");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_name = true;
    name = it->valuestring;
  }
  it = field(body, "description");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_desc = true;
    desc = it->valuestring;
  }
  it = field(body, "color");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_color = true;
    color = it->valuestring;
  }
  it = field(body, "status");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_status = true;
    status_val = it->valuestring;
  }
  it = field(body, "notes");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_notes = true;
    notes = it->valuestring;
  }
  it = field(body, "priority");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_priority = true;
    priority = it->valuestring;
  }
  it = field(body, "target_count");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_tc = true;
    tc = static_cast<int64_t>(it->valuedouble);
  }
  it = field(body, "target_parts_count");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_tpc = true;
    tpc = static_cast<int64_t>(it->valuedouble);
  }
  it = field(body, "target_sets");
  if (it != nullptr) {
    if (!cJSON_IsNull(it)) {
      if (!json_is_int(it)) return status_error(422, "Invalid request", status);
      ts = static_cast<int64_t>(it->valuedouble);
    }
    has_ts = true;
  }
  it = field(body, "parent_id");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_parent = true;
    parent_id = static_cast<int64_t>(it->valuedouble);
  }
  it = field(body, "budget");
  if (it != nullptr) {
    if (!cJSON_IsNull(it)) {
      if (!cJSON_IsNumber(it)) return status_error(422, "Invalid request", status);
      budget = it->valuedouble;
    }
    has_budget = true;
  }
  it = field(body, "tags");
  if (it != nullptr) {
    if (!cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      tags = it->valuestring;
    }
    has_tags = true;
  }
  it = field(body, "due_date");
  if (it != nullptr) {
    if (!cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr || !parse_due_date(it->valuestring, &due)) {
        return status_error(422, "Invalid request", status);
      }
    }
    has_due = true;
  }
  it = field(body, "url");
  if (it != nullptr) {
    url_present = true;
    if (!parse_url_json(it, &url_non_null, &url_val)) return status_error(422, "Invalid request", status);
  }

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow p;
  if (!fetch_project_locked(db, project_id, &p)) return status_error(404, "Project not found", status);
  if (has_status && !is_status(status_val)) return status_error(400, "Invalid status", status);
  if (has_priority && !is_priority(priority)) return status_error(400, "Invalid priority", status);
  bool new_has_parent = p.has_parent;
  int64_t new_parent = p.parent_id;
  if (has_parent) {
    if (parent_id == project_id) return status_error(400, "Project cannot be its own parent", status);
    if (parent_id != 0) {
      ProjectRow parent;
      if (!fetch_project_locked(db, parent_id, &parent)) {
        return status_error(400, "Parent project not found", status);
      }
      std::map<int64_t, ProjectNode> nodes;
      std::map<int64_t, std::vector<int64_t>> children;
      load_project_nodes_locked(db, &nodes, &children);
      const std::vector<int64_t> desc = descendants_of(children, project_id);
      for (const int64_t did : desc) {
        if (did == parent_id) {
          return status_error(400, "Project cannot be moved under one of its own sub-projects", status);
        }
      }
      new_has_parent = true;
      new_parent = parent_id;
    } else {
      new_has_parent = false;
      new_parent = 0;
    }
  }
  if (has_name) p.name = name;
  if (has_desc) { p.has_description = true; p.description = desc; }
  if (has_color) { p.has_color = true; p.color = color; }
  if (has_status) p.status = status_val;
  if (has_tc) { p.has_target_count = true; p.target_count = tc; }
  if (has_tpc) { p.has_target_parts = true; p.target_parts_count = tpc; }
  if (has_ts) { p.has_target_sets = (field(body, "target_sets") != nullptr && !cJSON_IsNull(field(body, "target_sets"))); p.target_sets = ts; }
  if (has_notes) { p.has_notes = true; p.notes = notes; }
  if (has_tags) { p.has_tags = (field(body, "tags") != nullptr && !cJSON_IsNull(field(body, "tags"))); p.tags = tags; }
  if (has_due) { p.has_due_date = (field(body, "due_date") != nullptr && !cJSON_IsNull(field(body, "due_date"))); p.due_date = due; }
  if (has_priority) p.priority = priority;
  if (has_budget) { p.has_budget = (field(body, "budget") != nullptr && !cJSON_IsNull(field(body, "budget"))); p.budget = budget; }
  if (url_present) { p.has_url = url_non_null; p.url = url_val; }
  p.has_parent = new_has_parent;
  p.parent_id = new_parent;

  const char *sql =
      "UPDATE projects SET name = ?1, description = ?2, color = ?3, status = ?4, url = ?5, cover_image_filename = ?6, "
      "target_count = ?7, target_parts_count = ?8, target_sets = ?9, notes = ?10, attachments = ?11, tags = ?12, "
      "due_date = ?13, priority = ?14, budget = ?15, is_template = ?16, template_source_id = ?17, parent_id = ?18, "
      "updated_at = CURRENT_TIMESTAMP WHERE id = ?19;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Project update failed", status);
  }
  sqlite3_bind_text(st, 1, p.name.c_str(), -1, SQLITE_TRANSIENT);
  bind_opt_text(st, 2, p.has_description, p.description);
  bind_opt_text(st, 3, p.has_color, p.color);
  sqlite3_bind_text(st, 4, p.status.c_str(), -1, SQLITE_TRANSIENT);
  bind_opt_text(st, 5, p.has_url, p.url);
  bind_opt_text(st, 6, p.has_cover, p.cover);
  bind_opt_int(st, 7, p.has_target_count, p.target_count);
  bind_opt_int(st, 8, p.has_target_parts, p.target_parts_count);
  bind_opt_int(st, 9, p.has_target_sets, p.target_sets);
  bind_opt_text(st, 10, p.has_notes, p.notes);
  bind_opt_text(st, 11, p.has_attachments, p.attachments);
  bind_opt_text(st, 12, p.has_tags, p.tags);
  bind_opt_text(st, 13, p.has_due_date, p.due_date);
  sqlite3_bind_text(st, 14, p.priority.c_str(), -1, SQLITE_TRANSIENT);
  if (p.has_budget) sqlite3_bind_double(st, 15, p.budget); else sqlite3_bind_null(st, 15);
  sqlite3_bind_int(st, 16, p.is_template ? 1 : 0);
  bind_opt_int(st, 17, p.has_template_source, p.template_source_id);
  bind_opt_int(st, 18, p.has_parent, p.parent_id);
  sqlite3_bind_int64(st, 19, project_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Project update failed", status);
  ProjectRow fresh;
  if (!fetch_project_locked(db, project_id, &fresh)) return status_error(404, "Project not found", status);
  cJSON *resp = full_json_locked(db, fresh);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_delete_json(int64_t project_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow p;
  if (!fetch_project_locked(db, project_id, &p)) return status_error(404, "Project not found", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE projects SET parent_id = ?1 WHERE parent_id = ?2;", -1, &st, nullptr) ==
      SQLITE_OK) {
    bind_opt_int(st, 1, p.has_parent, p.parent_id);
    sqlite3_bind_int64(st, 2, project_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  const char *cleanup[] = {
      "DELETE FROM project_bom_items WHERE project_id = ?1;",
      "UPDATE print_archives SET project_id = NULL WHERE project_id = ?1;",
      "UPDATE print_queue SET project_id = NULL WHERE project_id = ?1;",
      "UPDATE library_folders SET project_id = NULL WHERE project_id = ?1;",
      "DELETE FROM projects WHERE id = ?1;",
  };
  for (const char *sql : cleanup) {
    st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return status_error(500, "Project delete failed", status);
    sqlite3_bind_int64(st, 1, project_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Project delete failed", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "message", "Project deleted");
  if (status != nullptr) *status = 200;
  return o;
}
