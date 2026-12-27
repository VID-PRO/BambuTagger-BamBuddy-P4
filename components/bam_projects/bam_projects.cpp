// Phase 2c projects core (schema v23: projects + project_bom_items).

#include "bam_projects.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bam_archives.h"
#include "bam_auth_internal.h"
#include "bam_queue.h"
#include "bam_storage.h"
#include "bam_threemf.h"

using namespace bamauth;

namespace {

std::string s_data_dir;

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

// ---- printer scope (#1727) -------------------------------------------------

struct ProjectsPrinterScope {
  bool unrestricted = true;
  std::vector<int64_t> ids;  // sorted allowed printer ids when restricted
};

ProjectsPrinterScope projects_printer_scope_locked(const bam_projects_actor_t *actor) {
  ProjectsPrinterScope scope;
  if (actor == nullptr) return scope;
  bam_auth_caller_t caller = {};
  caller.auth_enabled = actor->auth_enabled;
  caller.via_api_key = actor->via_api_key;
  caller.via_jwt = actor->via_jwt;
  caller.has_user = actor->has_user;
  caller.user_id = actor->user_id;
  std::snprintf(caller.username, sizeof(caller.username), "%.99s", actor->username);
  caller.is_admin = actor->is_admin;
  caller.has_api_key = actor->has_api_key;
  caller.api_key_id = actor->api_key_id;
  bool unrestricted = false;
  std::vector<int64_t> ids;
  bam_auth_printer_scope_ids_locked(&caller, &unrestricted, &ids);
  scope.unrestricted = unrestricted;
  if (!unrestricted) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    scope.ids = std::move(ids);
  }
  return scope;
}

std::string printer_scope_in_list(const ProjectsPrinterScope &scope) {
  std::string in = "(";
  for (size_t i = 0; i < scope.ids.size(); i++) {
    if (i > 0) in += ",";
    in += std::to_string(scope.ids[i]);
  }
  in += ")";
  return in;
}

std::string printer_scope_where(const ProjectsPrinterScope &scope, const std::string &column, bool strict = false) {
  if (scope.unrestricted) return "";
  if (scope.ids.empty()) return strict ? "1 = 0" : "(" + column + " IS NULL)";
  const std::string in = column + " IN " + printer_scope_in_list(scope);
  return strict ? in : "(" + column + " IS NULL OR " + in + ")";
}

// WHERE predicate for archive scope. `by_runs` includes archives with an
// in-scope print log run; `table` is a table prefix like "a.".
std::string archive_scope_where(const ProjectsPrinterScope &scope, const std::string &table, bool by_runs) {
  if (!by_runs) return printer_scope_where(scope, table + "printer_id", false);
  if (scope.unrestricted) return "";
  if (scope.ids.empty()) return "(" + table + "printer_id IS NULL)";
  const std::string in = printer_scope_in_list(scope);
  const std::string archive_id = table.empty() ? "print_archives.id" : table + "id";
  return "(" + table + "printer_id IS NULL OR " + table + "printer_id IN " + in +
         " OR EXISTS (SELECT 1 FROM print_log_entries pl WHERE pl.archive_id = " + archive_id +
         " AND pl.printer_id IS NOT NULL AND pl.printer_id IN " + in + "))";
}

bool scope_allows_printer(const ProjectsPrinterScope &scope, bool has_printer, int64_t printer_id) {
  if (scope.unrestricted || !has_printer) return true;
  return std::binary_search(scope.ids.begin(), scope.ids.end(), printer_id);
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
  const ProjectsPrinterScope scope = projects_printer_scope_locked(actor);
  std::string sql = "SELECT id, print_name, thumbnail_path, status, filament_type, filament_color FROM print_archives "
                    "WHERE project_id = ?1 AND deleted_at IS NULL";
  if (owner_filter) sql += " AND created_by_id = ?2";
  const std::string scope_clause = printer_scope_where(scope, "printer_id", false);
  if (!scope_clause.empty()) sql += " AND " + scope_clause;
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


// ---- templates / BOM / links / cover helpers -------------------------------

int project_scope_mode(const bam_projects_actor_t *a, bool all_flag, bool own_flag, int64_t *uid) {
  *uid = 0;
  if (a == nullptr || !a->auth_enabled || !a->has_user) return 1;  // all
  if (all_flag) return 1;
  if (own_flag) {
    *uid = a->user_id;
    return 2;
  }
  return 0;
}

struct ArchiveNameInfo {
  bool has_name = false;
  std::string name;
};

void visible_archive_names_locked(sqlite3 *db, const std::vector<int64_t> &ids, const bam_projects_actor_t *actor,
                                  std::map<int64_t, ArchiveNameInfo> *out) {
  out->clear();
  int64_t uid = 0;
  const int mode = project_scope_mode(actor, actor != nullptr && actor->archives_read_all,
                                      actor != nullptr && actor->archives_read_own, &uid);
  if (mode == 0) return;
  const ProjectsPrinterScope scope = projects_printer_scope_locked(actor);
  std::set<int64_t> done;
  for (const int64_t id : ids) {
    if (id <= 0 || done.count(id) != 0) continue;
    done.insert(id);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT print_name, created_by_id, printer_id FROM print_archives WHERE id = ?1 AND "
                           "deleted_at IS NULL LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
      continue;
    }
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      const bool creator_ok = mode == 1 || (col_has(st, 1) && sqlite3_column_int64(st, 1) == uid);
      const bool has_printer = col_has(st, 2);
      const bool printer_ok =
          scope_allows_printer(scope, has_printer, has_printer ? sqlite3_column_int64(st, 2) : 0);
      if (creator_ok && printer_ok) {
        ArchiveNameInfo info;
        info.has_name = col_has(st, 0);
        info.name = col_text(st, 0);
        (*out)[id] = info;
      }
    }
    sqlite3_finalize(st);
  }
}

std::vector<int64_t> editable_ids_locked(sqlite3 *db, const char *table, const std::vector<int64_t> &ids,
                                         const bam_projects_actor_t *actor, bool all_flag, bool own_flag) {
  std::vector<int64_t> out;
  int64_t uid = 0;
  const int mode = project_scope_mode(actor, all_flag, own_flag, &uid);
  if (mode == 0) return out;
  const ProjectsPrinterScope scope = projects_printer_scope_locked(actor);
  std::set<int64_t> done;
  const std::string sql =
      std::string("SELECT created_by_id, printer_id FROM ") + table + " WHERE id = ?1 LIMIT 1;";
  for (const int64_t id : ids) {
    if (id <= 0 || done.count(id) != 0) continue;
    done.insert(id);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) continue;
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      const bool has_printer = col_has(st, 1);
      const bool printer_ok =
          scope_allows_printer(scope, has_printer, has_printer ? sqlite3_column_int64(st, 1) : 0);
      if (printer_ok && (mode == 1 || (col_has(st, 0) && sqlite3_column_int64(st, 0) == uid))) {
        out.push_back(id);
      }
    }
    sqlite3_finalize(st);
  }
  return out;
}

struct BomRow {
  int64_t id = 0, project_id = 0, quantity_needed = 1, quantity_acquired = 0, sort_order = 0, archive_id = 0;
  bool has_unit_price = false, has_sourcing_url = false, has_archive_id = false, has_stl_filename = false,
       has_remarks = false;
  double unit_price = 0.0;
  std::string name, sourcing_url, stl_filename, remarks, created_at, updated_at;
};

bool fetch_bom_row_locked(sqlite3 *db, int64_t item_id, int64_t project_id, BomRow *out) {
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, project_id, name, quantity_needed, quantity_acquired, unit_price, sourcing_url, archive_id, "
      "stl_filename, remarks, sort_order, created_at, updated_at FROM project_bom_items "
      "WHERE id = ?1 AND project_id = ?2 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, item_id);
  sqlite3_bind_int64(st, 2, project_id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    out->id = sqlite3_column_int64(st, 0);
    out->project_id = sqlite3_column_int64(st, 1);
    out->name = col_text(st, 2);
    out->quantity_needed = sqlite3_column_int64(st, 3);
    out->quantity_acquired = sqlite3_column_int64(st, 4);
    out->has_unit_price = col_has(st, 5);
    out->unit_price = sqlite3_column_double(st, 5);
    out->has_sourcing_url = col_has(st, 6);
    out->sourcing_url = col_text(st, 6);
    out->has_archive_id = col_has(st, 7);
    out->archive_id = sqlite3_column_int64(st, 7);
    out->has_stl_filename = col_has(st, 8);
    out->stl_filename = col_text(st, 8);
    out->has_remarks = col_has(st, 9);
    out->remarks = col_text(st, 9);
    out->sort_order = sqlite3_column_int64(st, 10);
    out->created_at = col_text(st, 11);
    out->updated_at = col_text(st, 12);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *bom_json(const BomRow &r, const std::map<int64_t, ArchiveNameInfo> &names) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(r.id));
  cJSON_AddNumberToObject(o, "project_id", static_cast<double>(r.project_id));
  cJSON_AddStringToObject(o, "name", r.name.c_str());
  cJSON_AddNumberToObject(o, "quantity_needed", static_cast<double>(r.quantity_needed));
  cJSON_AddNumberToObject(o, "quantity_acquired", static_cast<double>(r.quantity_acquired));
  add_nullable_num(o, "unit_price", r.has_unit_price, r.unit_price);
  add_nullable_str(o, "sourcing_url", r.has_sourcing_url, r.sourcing_url);
  const int64_t aid = r.has_archive_id ? r.archive_id : 0;
  const auto it = aid > 0 ? names.find(aid) : names.end();
  const bool visible = aid > 0 && it != names.end();
  add_nullable_int(o, "archive_id", visible, aid);
  if (visible && it->second.has_name) cJSON_AddStringToObject(o, "archive_name", it->second.name.c_str());
  else cJSON_AddNullToObject(o, "archive_name");
  add_nullable_str(o, "stl_filename", r.has_stl_filename, r.stl_filename);
  add_nullable_str(o, "remarks", r.has_remarks, r.remarks);
  cJSON_AddNumberToObject(o, "sort_order", static_cast<double>(r.sort_order));
  cJSON_AddBoolToObject(o, "is_complete", r.quantity_acquired >= r.quantity_needed);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(r.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(r.updated_at).c_str());
  return o;
}

bool parse_id_list_body(const cJSON *body, const char *key, std::vector<int64_t> *out) {
  if (body == nullptr || !cJSON_IsObject(body)) return false;
  const cJSON *arr = field(body, key);
  if (arr == nullptr || !cJSON_IsArray(arr)) return false;
  out->clear();
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, arr) {
    if (!json_is_int(it)) return false;
    out->push_back(static_cast<int64_t>(it->valuedouble));
  }
  return true;
}

std::string replace_all_str(std::string s, const std::string &from, const std::string &to) {
  if (from.empty()) return s;
  size_t pos = 0;
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.size(), to);
    pos += to.size();
  }
  return s;
}

int64_t project_copy_insert_locked(sqlite3 *db, const ProjectRow &src, const std::string &new_name,
                                   bool is_template, int64_t template_source_id, bool *ok) {
  *ok = false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO projects (name, description, color, status, target_count, target_parts_count, target_sets, "
      "notes, tags, priority, budget, url, is_template, template_source_id, created_at, updated_at) "
      "VALUES (?1, ?2, ?3, 'active', ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return 0;
  sqlite3_bind_text(st, 1, new_name.c_str(), -1, SQLITE_TRANSIENT);
  bind_opt_text(st, 2, src.has_description, src.description);
  bind_opt_text(st, 3, src.has_color, src.color);
  bind_opt_int(st, 4, src.has_target_count, src.target_count);
  bind_opt_int(st, 5, src.has_target_parts, src.target_parts_count);
  bind_opt_int(st, 6, src.has_target_sets, src.target_sets);
  bind_opt_text(st, 7, src.has_notes, src.notes);
  bind_opt_text(st, 8, src.has_tags, src.tags);
  sqlite3_bind_text(st, 9, src.priority.c_str(), -1, SQLITE_TRANSIENT);
  if (src.has_budget) sqlite3_bind_double(st, 10, src.budget); else sqlite3_bind_null(st, 10);
  bind_opt_text(st, 11, src.has_url, src.url);
  sqlite3_bind_int(st, 12, is_template ? 1 : 0);
  sqlite3_bind_int64(st, 13, template_source_id);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return 0;
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  st = nullptr;
  const char *bom_select =
      "SELECT name, quantity_needed, unit_price, sourcing_url, stl_filename, remarks, sort_order "
      "FROM project_bom_items WHERE project_id = ?1 ORDER BY id;";
  if (sqlite3_prepare_v2(db, bom_select, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, src.id);
    const char *bom_insert =
        "INSERT INTO project_bom_items (project_id, name, quantity_needed, quantity_acquired, unit_price, "
        "sourcing_url, stl_filename, remarks, sort_order) VALUES (?1, ?2, ?3, 0, ?4, ?5, ?6, ?7, ?8);";
    while (sqlite3_step(st) == SQLITE_ROW) {
      sqlite3_stmt *ins = nullptr;
      if (sqlite3_prepare_v2(db, bom_insert, -1, &ins, nullptr) != SQLITE_OK) break;
      sqlite3_bind_int64(ins, 1, new_id);
      const std::string bname = col_text(st, 0);
      sqlite3_bind_text(ins, 2, bname.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(ins, 3, sqlite3_column_int64(st, 1));
      if (col_has(st, 2)) sqlite3_bind_double(ins, 4, sqlite3_column_double(st, 2)); else sqlite3_bind_null(ins, 4);
      if (col_has(st, 3)) {
        const std::string v = col_text(st, 3);
        sqlite3_bind_text(ins, 5, v.c_str(), -1, SQLITE_TRANSIENT);
      } else {
        sqlite3_bind_null(ins, 5);
      }
      if (col_has(st, 4)) {
        const std::string v = col_text(st, 4);
        sqlite3_bind_text(ins, 6, v.c_str(), -1, SQLITE_TRANSIENT);
      } else {
        sqlite3_bind_null(ins, 6);
      }
      if (col_has(st, 5)) {
        const std::string v = col_text(st, 5);
        sqlite3_bind_text(ins, 7, v.c_str(), -1, SQLITE_TRANSIENT);
      } else {
        sqlite3_bind_null(ins, 7);
      }
      sqlite3_bind_int64(ins, 8, sqlite3_column_int64(st, 6));
      sqlite3_step(ins);
      sqlite3_finalize(ins);
    }
    sqlite3_finalize(st);
  }
  *ok = true;
  return new_id;
}

bool project_is_allowed_ext(const std::string &ext) {
  return ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".gif" || ext == ".webp";
}

std::string project_lower_ext(const std::string &filename) {
  const size_t dot = filename.find_last_of('.');
  if (dot == std::string::npos) return "";
  std::string ext = filename.substr(dot);
  for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext;
}

std::string project_cover_dir(int64_t project_id) {
  return s_data_dir + "/projects/" + std::to_string(project_id) + "/attachments";
}

bool project_make_dirs(const std::string &dir) {
  std::string current;
  size_t pos = 0;
  if (!dir.empty() && dir[0] == '/') {
    current = "/";
    pos = 1;
  }
  while (pos <= dir.size()) {
    const size_t next = dir.find('/', pos);
    const std::string part = next == std::string::npos ? dir.substr(pos) : dir.substr(pos, next - pos);
    if (!part.empty()) {
      if (!current.empty() && current.back() != '/') current += '/';
      current += part;
      if (mkdir(current.c_str(), 0777) != 0) {
        struct stat st = {};
        if (stat(current.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
      }
    }
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return true;
}

bool project_write_file(const std::string &path, const uint8_t *data, size_t len) {
  FILE *f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return false;
  const bool ok = len == 0 || std::fwrite(data, 1, len, f) == len;
  std::fclose(f);
  return ok;
}

bool project_read_file(const std::string &path, std::string *out) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  out->clear();
  char buf[1024];
  for (;;) {
    const size_t n = std::fread(buf, 1, sizeof(buf), f);
    if (n > 0) out->append(buf, n);
    if (n < sizeof(buf)) break;
  }
  const bool ok = std::ferror(f) == 0;
  std::fclose(f);
  return ok;
}


// ---- project archives/queue lists, file progress, timeline helpers ----------

cJSON *timeline_event_json(const char *event_type, const std::string &raw_timestamp, const char *title,
                           bool has_desc, const std::string &desc, cJSON *metadata) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "event_type", event_type);
  cJSON_AddStringToObject(o, "timestamp", to_iso_datetime(raw_timestamp).c_str());
  cJSON_AddStringToObject(o, "title", title);
  if (has_desc) cJSON_AddStringToObject(o, "description", desc.c_str());
  else cJSON_AddNullToObject(o, "description");
  if (metadata != nullptr) cJSON_AddItemToObject(o, "metadata", metadata);
  else cJSON_AddNullToObject(o, "metadata");
  return o;
}

bool queue_item_display_name_locked(sqlite3 *db, int64_t archive_id, int64_t library_file_id, int64_t queue_id,
                                    std::string *out) {
  if (archive_id > 0) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT print_name, filename, deleted_at FROM print_archives WHERE id = ?1 LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, archive_id);
      if (sqlite3_step(st) == SQLITE_ROW && !col_has(st, 2)) {
        const std::string pn = col_has(st, 0) ? col_text(st, 0) : "";
        const std::string fn = col_has(st, 1) ? col_text(st, 1) : "";
        const std::string name = !pn.empty() ? pn : fn;
        if (!name.empty()) {
          *out = name;
          sqlite3_finalize(st);
          return true;
        }
      }
      sqlite3_finalize(st);
    }
  }
  if (library_file_id > 0) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT filename, file_metadata FROM library_files WHERE id = ?1 LIMIT 1;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, library_file_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
        std::string meta_name;
        if (col_has(st, 1)) {
          const std::string meta = col_text(st, 1);
          cJSON *m = cJSON_ParseWithLength(meta.data(), meta.size());
          if (m != nullptr) {
            const cJSON *pn = cJSON_GetObjectItemCaseSensitive(m, "print_name");
            if (cJSON_IsString(pn) && pn->valuestring != nullptr && pn->valuestring[0] != '\0') {
              meta_name = pn->valuestring;
            }
            cJSON_Delete(m);
          }
        }
        if (!meta_name.empty()) {
          *out = meta_name;
          sqlite3_finalize(st);
          return true;
        }
        if (col_has(st, 0)) {
          const std::string fn = col_text(st, 0);
          if (!fn.empty()) {
            *out = fn;
            sqlite3_finalize(st);
            return true;
          }
        }
      }
      sqlite3_finalize(st);
    }
  }
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT lf.filename FROM print_queue_variants v JOIN library_files lf ON lf.id = v.library_file_id "
      "WHERE v.queue_item_id = ?1 ORDER BY v.position, v.id LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, queue_id);
    if (sqlite3_step(st) == SQLITE_ROW && col_has(st, 0)) {
      const std::string fn = col_text(st, 0);
      sqlite3_finalize(st);
      if (!fn.empty()) {
        *out = fn;
        return true;
      }
      return false;
    }
    sqlite3_finalize(st);
  }
  return false;
}


// ---- export / import helpers ------------------------------------------------

bool import_safe_path_part(const std::string &part) {
  if (part.empty()) return false;
  if (part.find('\0') != std::string::npos) return false;
  if (part[0] == '/' || part[0] == '\\') return false;
  // Reject any path component that walks up.
  size_t pos = 0;
  while (pos <= part.size()) {
    size_t next = part.find_first_of("/\\", pos);
    const std::string comp = next == std::string::npos ? part.substr(pos) : part.substr(pos, next - pos);
    if (comp == "..") return false;
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return true;
}

bool library_folder_visible_locked(sqlite3 *db, int64_t folder_id, const bam_projects_actor_t *actor) {
  if (actor == nullptr || !actor->auth_enabled || actor->library_read_all) return true;
  if (!actor->library_read_own) return false;
  const int64_t uid = actor->has_user ? actor->user_id : 0;
  struct FInfo {
    int64_t id = 0, parent = 0;
    bool has_parent = false, shared = false, has_creator = false;
    int64_t creator = 0;
  };
  std::map<int64_t, FInfo> all;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, parent_id, created_by_id, shared FROM library_folders ORDER BY id;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  while (sqlite3_step(st) == SQLITE_ROW) {
    FInfo f;
    f.id = sqlite3_column_int64(st, 0);
    f.has_parent = col_has(st, 1);
    f.parent = sqlite3_column_int64(st, 1);
    f.has_creator = col_has(st, 2);
    f.creator = sqlite3_column_int64(st, 2);
    f.shared = sqlite3_column_int(st, 3) != 0;
    all[f.id] = f;
  }
  sqlite3_finalize(st);
  std::set<int64_t> reachable;
  for (const auto &kv : all) {
    const FInfo &f = kv.second;
    if ((f.has_creator && f.creator == uid) || f.shared) {
      reachable.insert(f.id);
      continue;
    }
    if (uid > 0) {
      sqlite3_stmt *qs = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT 1 FROM library_files WHERE folder_id = ?1 AND deleted_at IS NULL "
                                 "AND created_by_id = ?2 LIMIT 1;", -1, &qs, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(qs, 1, f.id);
        sqlite3_bind_int64(qs, 2, uid);
        if (sqlite3_step(qs) == SQLITE_ROW) reachable.insert(f.id);
        sqlite3_finalize(qs);
      }
    } else {
      sqlite3_stmt *qs = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT 1 FROM library_files WHERE folder_id = ?1 AND deleted_at IS NULL "
                                 "AND created_by_id IS NULL LIMIT 1;", -1, &qs, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(qs, 1, f.id);
        if (sqlite3_step(qs) == SQLITE_ROW) reachable.insert(f.id);
        sqlite3_finalize(qs);
      }
    }
    if (f.has_parent && all.count(f.parent) != 0) all[f.id].parent = f.parent;
  }
  // Add ancestors of reachable folders using the original parent map.
  std::map<int64_t, int64_t> parent_of;
  std::map<int64_t, bool> has_parent_of;
  sqlite3_stmt *ps = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id, parent_id FROM library_folders;", -1, &ps, nullptr) == SQLITE_OK) {
    while (sqlite3_step(ps) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(ps, 0);
      has_parent_of[id] = col_has(ps, 1);
      parent_of[id] = sqlite3_column_int64(ps, 1);
    }
    sqlite3_finalize(ps);
  }
  std::vector<int64_t> seed(reachable.begin(), reachable.end());
  for (int64_t fid : seed) {
    int guard = 0;
    while (has_parent_of.count(fid) != 0 && has_parent_of[fid] && guard++ < 1000) {
      const int64_t parent = parent_of[fid];
      if (parent <= 0) break;
      reachable.insert(parent);
      fid = parent;
    }
  }
  return reachable.count(folder_id) != 0;
}

cJSON *build_project_export_data_locked(sqlite3 *db, const ProjectRow &p, const bam_projects_actor_t *actor,
                                        std::vector<std::pair<std::string, std::vector<uint8_t>>> *files_out,
                                        int *status) {
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return status_error(500, "out of memory", status);
  cJSON_AddStringToObject(root, "name", p.name.c_str());
  add_nullable_str(root, "description", p.has_description, p.description);
  add_nullable_str(root, "color", p.has_color, p.color);
  cJSON_AddStringToObject(root, "status", p.status.c_str());
  add_nullable_int(root, "target_count", p.has_target_count, p.target_count);
  add_nullable_int(root, "target_parts_count", p.has_target_parts, p.target_parts_count);
  add_nullable_int(root, "target_sets", p.has_target_sets, p.target_sets);
  add_nullable_str(root, "notes", p.has_notes, p.notes);
  add_nullable_str(root, "tags", p.has_tags, p.tags);
  if (p.has_due_date && !p.due_date.empty()) cJSON_AddStringToObject(root, "due_date", to_iso_datetime(p.due_date).c_str());
  else cJSON_AddNullToObject(root, "due_date");
  cJSON_AddStringToObject(root, "priority", p.priority.c_str());
  add_nullable_num(root, "budget", p.has_budget, p.budget);
  cJSON *bom_arr = cJSON_CreateArray();
  cJSON_AddItemToObject(root, "bom_items", bom_arr);
  {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT name, quantity_needed, quantity_acquired, unit_price, sourcing_url, stl_filename, remarks "
        "FROM project_bom_items WHERE project_id = ?1 ORDER BY sort_order, id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, p.id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        cJSON *o = cJSON_CreateObject();
        if (o == nullptr) continue;
        cJSON_AddStringToObject(o, "name", col_text(st, 0).c_str());
        cJSON_AddNumberToObject(o, "quantity_needed", sqlite3_column_int64(st, 1));
        cJSON_AddNumberToObject(o, "quantity_acquired", sqlite3_column_int64(st, 2));
        add_nullable_num(o, "unit_price", col_has(st, 3), sqlite3_column_double(st, 3));
        add_nullable_str(o, "sourcing_url", col_has(st, 4), col_text(st, 4));
        add_nullable_str(o, "stl_filename", col_has(st, 5), col_text(st, 5));
        add_nullable_str(o, "remarks", col_has(st, 6), col_text(st, 6));
        cJSON_AddItemToArray(bom_arr, o);
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *folders_arr = cJSON_CreateArray();
  cJSON_AddItemToObject(root, "linked_folders", folders_arr);
  {
    sqlite3_stmt *st = nullptr;
    const char *sql = "SELECT id, name FROM library_folders WHERE project_id = ?1 ORDER BY name, id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, p.id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const int64_t folder_id = sqlite3_column_int64(st, 0);
        const std::string folder_name = col_text(st, 1);
        if (!library_folder_visible_locked(db, folder_id, actor)) continue;
        cJSON *fo = cJSON_CreateObject();
        if (fo == nullptr) continue;
        cJSON_AddStringToObject(fo, "name", folder_name.c_str());
        cJSON *fa = cJSON_CreateArray();
        cJSON_AddItemToObject(fo, "files", fa);
        const bool reads_all = actor == nullptr || !actor->auth_enabled || actor->library_read_all;
        const int64_t uid = (actor != nullptr && actor->has_user) ? actor->user_id : 0;
        std::string fsql =
            "SELECT filename, file_type, notes, file_path, thumbnail_path FROM library_files "
            "WHERE folder_id = ?1 AND deleted_at IS NULL";
        if (!reads_all) {
          fsql += uid > 0 ? " AND created_by_id = ?2" : " AND created_by_id IS NULL";
        }
        fsql += " ORDER BY filename, id;";
        sqlite3_stmt *fs = nullptr;
        if (sqlite3_prepare_v2(db, fsql.c_str(), -1, &fs, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(fs, 1, folder_id);
          if (!reads_all && uid > 0) sqlite3_bind_int64(fs, 2, uid);
          while (sqlite3_step(fs) == SQLITE_ROW) {
            const std::string fname = col_text(fs, 0);
            const std::string ftype = col_text(fs, 1);
            const bool has_notes = col_has(fs, 2);
            const std::string notes = col_text(fs, 2);
            const std::string fpath = col_has(fs, 3) ? col_text(fs, 3) : "";
            const std::string tpath = col_has(fs, 4) ? col_text(fs, 4) : "";
            cJSON *fobj = cJSON_CreateObject();
            if (fobj != nullptr) {
              cJSON_AddStringToObject(fobj, "filename", fname.c_str());
              cJSON_AddStringToObject(fobj, "file_type", ftype.c_str());
              add_nullable_str(fobj, "notes", has_notes, notes);
              cJSON_AddItemToArray(fa, fobj);
            }
            if (files_out != nullptr && !fpath.empty()) {
              std::string bytes;
              if (project_read_file(s_data_dir + "/" + fpath, &bytes)) {
                files_out->push_back({"files/" + folder_name + "/" + fname,
                                      std::vector<uint8_t>(bytes.begin(), bytes.end())});
                if (!tpath.empty()) {
                  std::string tbytes;
                  if (project_read_file(s_data_dir + "/" + tpath, &tbytes)) {
                    files_out->push_back({"files/" + folder_name + "/.thumbnails/" + fname + ".png",
                                          std::vector<uint8_t>(tbytes.begin(), tbytes.end())});
                  }
                }
              }
            }
          }
          sqlite3_finalize(fs);
        }
        cJSON_AddItemToArray(folders_arr, fo);
      }
      sqlite3_finalize(st);
    }
  }
  return root;
}

struct ImportBom {
  std::string name;
  int64_t quantity_needed = 1, quantity_acquired = 0;
  bool has_price = false, has_src = false, has_stl = false, has_rem = false;
  double price = 0;
  std::string src, stl, rem;
};

bool import_parse_strict(const cJSON *body, ProjectRow *p, std::vector<ImportBom> *bom,
                         std::vector<std::string> *folders) {
  if (body == nullptr || !cJSON_IsObject(body)) return false;
  const cJSON *name_j = field(body, "name");
  if (name_j == nullptr || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) return false;
  *p = ProjectRow{};
  p->name = name_j->valuestring;
  p->status = "active";
  p->priority = "normal";
  if (!parse_opt_str(body, "description", &p->has_description, &p->description) ||
      !parse_opt_str(body, "color", &p->has_color, &p->color) ||
      !parse_opt_str(body, "notes", &p->has_notes, &p->notes) ||
      !parse_opt_str(body, "tags", &p->has_tags, &p->tags) ||
      !parse_opt_int(body, "target_count", &p->has_target_count, &p->target_count) ||
      !parse_opt_int(body, "target_parts_count", &p->has_target_parts, &p->target_parts_count) ||
      !parse_opt_int(body, "target_sets", &p->has_target_sets, &p->target_sets) ||
      !parse_opt_double(body, "budget", &p->has_budget, &p->budget)) {
    return false;
  }
  const cJSON *st = field(body, "status");
  if (st != nullptr) {
    if (!cJSON_IsString(st) || st->valuestring == nullptr) return false;
    p->status = is_status(st->valuestring) ? st->valuestring : "active";
  }
  const cJSON *pr = field(body, "priority");
  if (pr != nullptr) {
    if (!cJSON_IsString(pr) || pr->valuestring == nullptr) return false;
    p->priority = is_priority(pr->valuestring) ? pr->valuestring : "normal";
  }
  const cJSON *due = field(body, "due_date");
  if (due != nullptr && !cJSON_IsNull(due)) {
    if (!cJSON_IsString(due) || due->valuestring == nullptr ||
        !parse_due_date(due->valuestring, &p->due_date)) return false;
    p->has_due_date = true;
  }
  bom->clear();
  const cJSON *bom_j = field(body, "bom_items");
  if (bom_j != nullptr) {
    if (!cJSON_IsArray(bom_j)) return false;
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, bom_j) {
      if (!cJSON_IsObject(it)) return false;
      const cJSON *bn = field(it, "name");
      const cJSON *qn = field(it, "quantity_needed");
      const cJSON *qa = field(it, "quantity_acquired");
      if (bn == nullptr || !cJSON_IsString(bn) || bn->valuestring == nullptr) return false;
      if (qn == nullptr || !json_is_int(qn) || qa == nullptr || !json_is_int(qa)) return false;
      ImportBom b;
      b.name = bn->valuestring;
      b.quantity_needed = static_cast<int64_t>(qn->valuedouble);
      b.quantity_acquired = static_cast<int64_t>(qa->valuedouble);
      const cJSON *up = field(it, "unit_price");
      const cJSON *su = field(it, "sourcing_url");
      const cJSON *sf = field(it, "stl_filename");
      const cJSON *rm = field(it, "remarks");
      if (up == nullptr || su == nullptr || sf == nullptr || rm == nullptr) return false;
      if (!cJSON_IsNull(up)) {
        if (!cJSON_IsNumber(up)) return false;
        b.has_price = true;
        b.price = up->valuedouble;
      }
      if (!cJSON_IsNull(su)) {
        if (!cJSON_IsString(su) || su->valuestring == nullptr) return false;
        b.has_src = true;
        b.src = su->valuestring;
      }
      if (!cJSON_IsNull(sf)) {
        if (!cJSON_IsString(sf) || sf->valuestring == nullptr) return false;
        b.has_stl = true;
        b.stl = sf->valuestring;
      }
      if (!cJSON_IsNull(rm)) {
        if (!cJSON_IsString(rm) || rm->valuestring == nullptr) return false;
        b.has_rem = true;
        b.rem = rm->valuestring;
      }
      bom->push_back(b);
    }
  }
  folders->clear();
  const cJSON *lf_j = field(body, "linked_folders");
  if (lf_j != nullptr) {
    if (!cJSON_IsArray(lf_j)) return false;
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, lf_j) {
      if (!cJSON_IsObject(it)) return false;
      const cJSON *fn = field(it, "name");
      if (fn == nullptr || !cJSON_IsString(fn) || fn->valuestring == nullptr) return false;
      folders->push_back(fn->valuestring);
    }
  }
  return true;
}

void import_parse_lenient(const cJSON *data, ProjectRow *p, std::vector<ImportBom> *bom,
                          std::vector<std::string> *folders) {
  *p = ProjectRow{};
  const cJSON *name_j = field(data, "name");
  p->name = (name_j != nullptr && cJSON_IsString(name_j) && name_j->valuestring != nullptr)
                ? name_j->valuestring
                : "Imported Project";
  const cJSON *st = field(data, "status");
  p->status = (st != nullptr && cJSON_IsString(st) && st->valuestring != nullptr && is_status(st->valuestring))
                  ? st->valuestring
                  : "active";
  const cJSON *pr = field(data, "priority");
  p->priority = (pr != nullptr && cJSON_IsString(pr) && pr->valuestring != nullptr &&
                 is_priority(pr->valuestring))
                    ? pr->valuestring
                    : "normal";
  const cJSON *it = field(data, "description");
  if (it != nullptr && cJSON_IsString(it) && it->valuestring != nullptr) {
    p->has_description = true;
    p->description = it->valuestring;
  }
  it = field(data, "color");
  if (it != nullptr && cJSON_IsString(it) && it->valuestring != nullptr) {
    p->has_color = true;
    p->color = it->valuestring;
  }
  it = field(data, "notes");
  if (it != nullptr && cJSON_IsString(it) && it->valuestring != nullptr) {
    p->has_notes = true;
    p->notes = it->valuestring;
  }
  it = field(data, "tags");
  if (it != nullptr && cJSON_IsString(it) && it->valuestring != nullptr) {
    p->has_tags = true;
    p->tags = it->valuestring;
  }
  for (const auto &kv : std::vector<std::pair<const char *, std::pair<bool *, int64_t *>>>{
           {"target_count", {&p->has_target_count, &p->target_count}},
           {"target_parts_count", {&p->has_target_parts, &p->target_parts_count}},
           {"target_sets", {&p->has_target_sets, &p->target_sets}}}) {
    it = field(data, kv.first);
    if (it != nullptr && json_is_int(it)) {
      *kv.second.first = true;
      *kv.second.second = static_cast<int64_t>(it->valuedouble);
    }
  }
  it = field(data, "budget");
  if (it != nullptr && cJSON_IsNumber(it)) {
    p->has_budget = true;
    p->budget = it->valuedouble;
  }
  it = field(data, "due_date");
  if (it != nullptr && cJSON_IsString(it) && it->valuestring != nullptr && it->valuestring[0] != '\0' &&
      parse_due_date(it->valuestring, &p->due_date)) {
    p->has_due_date = true;
  }
  bom->clear();
  const cJSON *bom_j = field(data, "bom_items");
  if (bom_j != nullptr && cJSON_IsArray(bom_j)) {
    const cJSON *bi = nullptr;
    cJSON_ArrayForEach(bi, bom_j) {
      if (!cJSON_IsObject(bi)) continue;
      ImportBom b;
      const cJSON *bn = field(bi, "name");
      b.name = (bn != nullptr && cJSON_IsString(bn) && bn->valuestring != nullptr) ? bn->valuestring : "Unnamed";
      const cJSON *qn = field(bi, "quantity_needed");
      if (qn != nullptr && json_is_int(qn)) b.quantity_needed = static_cast<int64_t>(qn->valuedouble);
      const cJSON *qa = field(bi, "quantity_acquired");
      if (qa != nullptr && json_is_int(qa)) b.quantity_acquired = static_cast<int64_t>(qa->valuedouble);
      const cJSON *up = field(bi, "unit_price");
      if (up != nullptr && cJSON_IsNumber(up)) { b.has_price = true; b.price = up->valuedouble; }
      auto opt = [&bi](const char *k, bool *has, std::string *out) {
        const cJSON *v = field(bi, k);
        if (v != nullptr && cJSON_IsString(v) && v->valuestring != nullptr) {
          *has = true;
          *out = v->valuestring;
        }
      };
      opt("sourcing_url", &b.has_src, &b.src);
      opt("stl_filename", &b.has_stl, &b.stl);
      opt("remarks", &b.has_rem, &b.rem);
      bom->push_back(b);
    }
  }
  folders->clear();
  const cJSON *lf_j = field(data, "linked_folders");
  if (lf_j != nullptr && cJSON_IsArray(lf_j)) {
    const cJSON *fi = nullptr;
    cJSON_ArrayForEach(fi, lf_j) {
      if (!cJSON_IsObject(fi)) continue;
      const cJSON *fn = field(fi, "name");
      if (fn != nullptr && cJSON_IsString(fn) && fn->valuestring != nullptr && fn->valuestring[0] != '\0') {
        folders->push_back(fn->valuestring);
      }
    }
  }
}

int64_t import_create_project_locked(sqlite3 *db, const ProjectRow &p, const std::vector<ImportBom> &bom) {
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO projects (name, description, color, status, target_count, target_parts_count, target_sets, "
      "notes, tags, due_date, priority, budget, created_at, updated_at) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return 0;
  sqlite3_bind_text(st, 1, p.name.c_str(), -1, SQLITE_TRANSIENT);
  bind_opt_text(st, 2, p.has_description, p.description);
  bind_opt_text(st, 3, p.has_color, p.color);
  sqlite3_bind_text(st, 4, p.status.c_str(), -1, SQLITE_TRANSIENT);
  bind_opt_int(st, 5, p.has_target_count, p.target_count);
  bind_opt_int(st, 6, p.has_target_parts, p.target_parts_count);
  bind_opt_int(st, 7, p.has_target_sets, p.target_sets);
  bind_opt_text(st, 8, p.has_notes, p.notes);
  bind_opt_text(st, 9, p.has_tags, p.tags);
  bind_opt_text(st, 10, p.has_due_date, p.due_date);
  sqlite3_bind_text(st, 11, p.priority.c_str(), -1, SQLITE_TRANSIENT);
  if (p.has_budget) sqlite3_bind_double(st, 12, p.budget); else sqlite3_bind_null(st, 12);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return 0;
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  for (size_t i = 0; i < bom.size(); i++) {
    const auto &b = bom[i];
    st = nullptr;
    const char *bsql =
        "INSERT INTO project_bom_items (project_id, name, quantity_needed, quantity_acquired, unit_price, "
        "sourcing_url, stl_filename, remarks, sort_order) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);";
    if (sqlite3_prepare_v2(db, bsql, -1, &st, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_int64(st, 1, new_id);
    sqlite3_bind_text(st, 2, b.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, b.quantity_needed);
    sqlite3_bind_int64(st, 4, b.quantity_acquired);
    if (b.has_price) sqlite3_bind_double(st, 5, b.price); else sqlite3_bind_null(st, 5);
    if (b.has_src) sqlite3_bind_text(st, 6, b.src.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
    if (b.has_stl) sqlite3_bind_text(st, 7, b.stl.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 7);
    if (b.has_rem) sqlite3_bind_text(st, 8, b.rem.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 8);
    sqlite3_bind_int64(st, 9, static_cast<int64_t>(i));
    const bool bok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!bok) return 0;
  }
  return new_id;
}

int64_t import_link_folder_locked(sqlite3 *db, const std::string &name, int64_t project_id,
                                  const bam_projects_actor_t *actor) {
  const bool can_link_all = actor == nullptr || !actor->auth_enabled || actor->library_update_all;
  if (can_link_all) {
    sqlite3_stmt *st = nullptr;
    const char *sql = "SELECT id FROM library_folders WHERE name = ?1 AND parent_id IS NULL AND is_external = 0 "
                      "ORDER BY id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
      bool found = false;
      int64_t fid = 0;
      if (sqlite3_step(st) == SQLITE_ROW) {
        found = true;
        fid = sqlite3_column_int64(st, 0);
      }
      sqlite3_finalize(st);
      if (found) {
        sqlite3_stmt *up = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE library_folders SET project_id = ?1, updated_at = CURRENT_TIMESTAMP "
                                   "WHERE id = ?2;", -1, &up, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(up, 1, project_id);
          sqlite3_bind_int64(up, 2, fid);
          sqlite3_step(up);
          sqlite3_finalize(up);
        }
        return fid;
      }
    }
  }
  const int64_t uid = (actor != nullptr && actor->auth_enabled && actor->has_user) ? actor->user_id : 0;
  sqlite3_stmt *st = nullptr;
  const char *ins =
      "INSERT INTO library_folders (name, project_id, is_external, external_readonly, external_show_hidden, "
      "created_by_id, shared, created_at, updated_at) VALUES (?1, ?2, 0, 0, 0, ?3, 1, CURRENT_TIMESTAMP, "
      "CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, ins, -1, &st, nullptr) != SQLITE_OK) return 0;
  sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, project_id);
  if (uid > 0) sqlite3_bind_int64(st, 3, uid); else sqlite3_bind_null(st, 3);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok ? sqlite3_last_insert_rowid(db) : 0;
}

std::string import_classify_file(const std::string &filename, const uint8_t *data, size_t len) {
  std::string lower = filename;
  for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".3mf") == 0) {
    bamthreemf::Metadata meta;
    const bool ok = bamthreemf::parse(data, len, &meta);
    return ok && meta.has_gcode ? "gcode.3mf" : "3mf";
  }
  if (lower.size() >= 6 && lower.compare(lower.size() - 6, 6, ".gcode") == 0) return "gcode";
  const size_t slash = filename.find_last_of("/\\");
  const std::string base = slash == std::string::npos ? filename : filename.substr(slash + 1);
  const size_t dot = base.find_last_of('.');
  if (dot == std::string::npos || dot == 0) return "unknown";
  std::string ext = base.substr(dot + 1);
  for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext.empty() ? "unknown" : ext;
}

bool import_linked_files_locked(sqlite3 *db, int64_t project_id, const std::vector<std::string> &folders,
                                const std::vector<std::pair<std::string, std::vector<uint8_t>>> &zip_files,
                                const bam_projects_actor_t *actor, std::string *error) {
  const int64_t uid = (actor != nullptr && actor->auth_enabled && actor->has_user) ? actor->user_id : 0;
  for (const std::string &folder_name : folders) {
    if (folder_name.empty()) continue;
    if (!import_safe_path_part(folder_name)) {
      *error = "Invalid path in upload";
      return false;
    }
    const int64_t folder_id = import_link_folder_locked(db, folder_name, project_id, actor);
    if (folder_id <= 0) {
      *error = "Invalid path in upload";
      return false;
    }
    const std::string prefix = "files/" + folder_name + "/";
    for (const auto &zf : zip_files) {
      const std::string &zip_path = zf.first;
      if (zip_path.compare(0, prefix.size(), prefix) != 0) continue;
      if (zip_path.find("/.thumbnails/") != std::string::npos) continue;
      const std::string rel = zip_path.substr(prefix.size());
      if (rel.empty()) continue;
      // Split path on '/' and validate every part.
      std::vector<std::string> parts;
      size_t pos = 0;
      bool bad_part = false;
      while (pos <= rel.size()) {
        const size_t next = rel.find('/', pos);
        const std::string part = next == std::string::npos ? rel.substr(pos) : rel.substr(pos, next - pos);
        if (!part.empty()) {
          if (!import_safe_path_part(part)) { bad_part = true; break; }
          parts.push_back(part);
        }
        if (next == std::string::npos) break;
        pos = next + 1;
      }
      if (bad_part || parts.empty() || !import_safe_path_part(folder_name)) {
        *error = "Invalid path in upload";
        return false;
      }
      std::string suffix;
      std::string lower = rel;
      for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (lower.size() >= 10 && lower.compare(lower.size() - 10, 10, ".gcode.3mf") == 0) {
        suffix = ".gcode.3mf";
      } else {
        const std::string &last = parts.back();
        const size_t dot = last.find_last_of('.');
        if (dot != std::string::npos && dot != 0) suffix = "." + last.substr(dot + 1);
        for (char &c : suffix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      const std::string rel_file = "library/library_" + random_hex(16) + suffix;
      if (!project_write_file(s_data_dir + "/" + rel_file, zf.second.data(), zf.second.size())) {
        *error = "Invalid path in upload";
        return false;
      }
      const std::string file_type = import_classify_file(rel, zf.second.data(), zf.second.size());
      sqlite3_stmt *ins = nullptr;
      const char *sql =
          "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, created_by_id, "
          "created_at, updated_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
      if (sqlite3_prepare_v2(db, sql, -1, &ins, nullptr) != SQLITE_OK) {
        *error = "Invalid request";
        return false;
      }
      sqlite3_bind_int64(ins, 1, folder_id);
      sqlite3_bind_text(ins, 2, rel.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(ins, 3, rel_file.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(ins, 4, file_type.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(ins, 5, static_cast<int64_t>(zf.second.size()));
      if (uid > 0) sqlite3_bind_int64(ins, 6, uid); else sqlite3_bind_null(ins, 6);
      const bool ok = sqlite3_step(ins) == SQLITE_DONE;
      sqlite3_finalize(ins);
      if (!ok) {
        *error = "Invalid request";
        return false;
      }
    }
  }
  return true;
}

cJSON *import_commit_locked(sqlite3 *db, const ProjectRow &p, const std::vector<ImportBom> &bom,
                            const std::vector<std::string> &folders,
                            const std::vector<std::pair<std::string, std::vector<uint8_t>>> &zip_files,
                            const bam_projects_actor_t *actor, int *status) {
  const int64_t new_id = import_create_project_locked(db, p, bom);
  if (new_id <= 0) return status_error(500, "Project creation failed", status);
  std::string problem;
  if (!import_linked_files_locked(db, new_id, folders, zip_files, actor, &problem)) {
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    return status_error(400, problem.c_str(), status);
  }
  sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
  ProjectRow fresh;
  if (!fetch_project_locked(db, new_id, &fresh)) return status_error(500, "Project creation failed", status);
  cJSON *resp = full_json_locked(db, fresh);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

// ---- scoped archive views (#1727) ------------------------------------------

struct ScopedRun {
  int64_t id = 0;
  bool has_printer = false;
  int64_t printer_id = 0;
  bool has_status = false;
  std::string status;
  bool has_started_at = false;
  std::string started_at;
  bool has_completed_at = false;
  std::string completed_at;
  bool has_created_at = false;
  std::string created_at;
  bool has_plate_id = false;
  int64_t plate_id = 0;
  bool has_failure_reason = false;
  std::string failure_reason;
  bool has_user_verdict = false;
  std::string user_verdict;
  bool has_user_verdict_source = false;
  std::string user_verdict_source;
  bool has_user_verdict_at = false;
  std::string user_verdict_at;
  bool has_confirm_requested = false;
  bool confirm_requested = false;
  bool has_photos = false;
  std::string photos_raw;
  bool has_timelapse_path = false;
  std::string timelapse_path;
  bool has_timelapse_baseline = false;
  std::string timelapse_baseline;
  bool has_energy_kwh = false;
  double energy_kwh = 0.0;
  bool has_energy_cost = false;
  double energy_cost = 0.0;
  bool has_wear_cost = false;
  double wear_cost = 0.0;
};

std::string scoped_photo_str(const cJSON *it) {
  if (it == nullptr || cJSON_IsNull(it)) return "None";
  if (cJSON_IsString(it)) return it->valuestring != nullptr ? std::string(it->valuestring) : std::string();
  if (cJSON_IsBool(it)) return cJSON_IsTrue(it) ? "True" : "False";
  if (cJSON_IsNumber(it)) {
    char buf[64];
    const double d = it->valuedouble;
    if (std::isfinite(d) && std::floor(d) == d && std::fabs(d) < 1e15) {
      std::snprintf(buf, sizeof(buf), "%.0f", d);
    } else {
      std::snprintf(buf, sizeof(buf), "%.15g", d);
    }
    return std::string(buf);
  }
  char *printed = cJSON_PrintUnformatted(it);
  if (printed == nullptr) return std::string();
  std::string out(printed);
  cJSON_free(printed);
  return out;
}

bool photos_from_text(const std::string &raw, std::vector<std::string> *out) {
  out->clear();
  cJSON *arr = cJSON_ParseWithLength(raw.data(), static_cast<int>(raw.size()));
  if (arr == nullptr) return false;
  if (!cJSON_IsArray(arr)) {
    cJSON_Delete(arr);
    return false;
  }
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, arr) out->push_back(scoped_photo_str(it));
  cJSON_Delete(arr);
  return true;
}

void response_photos(const cJSON *data, std::vector<std::string> *out) {
  out->clear();
  const cJSON *photos = cJSON_GetObjectItemCaseSensitive(data, "photos");
  if (photos == nullptr || !cJSON_IsArray(photos)) return;
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, photos) out->push_back(scoped_photo_str(it));
}

void load_scoped_runs_locked(sqlite3 *db, const std::vector<int64_t> &ids,
                             std::map<int64_t, std::vector<ScopedRun>> *out) {
  out->clear();
  if (ids.empty()) return;
  std::string sql =
      "SELECT id, archive_id, printer_id, status, started_at, completed_at, created_at, plate_id, failure_reason, "
      "user_verdict, user_verdict_source, user_verdict_at, confirm_requested, photos, timelapse_path, "
      "timelapse_baseline, energy_kwh, energy_cost, wear_cost FROM print_log_entries WHERE archive_id IN (";
  for (size_t i = 0; i < ids.size(); i++) sql += i == 0 ? "?" : ",?";
  sql += ") ORDER BY id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
  int idx = 1;
  for (const int64_t id : ids) sqlite3_bind_int64(st, idx++, id);
  while (sqlite3_step(st) == SQLITE_ROW) {
    ScopedRun r;
    r.id = sqlite3_column_int64(st, 0);
    const int64_t archive_id = sqlite3_column_int64(st, 1);
    r.has_printer = col_has(st, 2);
    r.printer_id = sqlite3_column_int64(st, 2);
    r.has_status = col_has(st, 3);
    r.status = col_text(st, 3);
    r.has_started_at = col_has(st, 4);
    r.started_at = col_text(st, 4);
    r.has_completed_at = col_has(st, 5);
    r.completed_at = col_text(st, 5);
    r.has_created_at = col_has(st, 6);
    r.created_at = col_text(st, 6);
    r.has_plate_id = col_has(st, 7);
    r.plate_id = sqlite3_column_int64(st, 7);
    r.has_failure_reason = col_has(st, 8);
    r.failure_reason = col_text(st, 8);
    r.has_user_verdict = col_has(st, 9);
    r.user_verdict = col_text(st, 9);
    r.has_user_verdict_source = col_has(st, 10);
    r.user_verdict_source = col_text(st, 10);
    r.has_user_verdict_at = col_has(st, 11);
    r.user_verdict_at = col_text(st, 11);
    r.has_confirm_requested = col_has(st, 12);
    r.confirm_requested = sqlite3_column_int(st, 12) != 0;
    r.has_photos = col_has(st, 13);
    r.photos_raw = col_text(st, 13);
    r.has_timelapse_path = col_has(st, 14);
    r.timelapse_path = col_text(st, 14);
    r.has_timelapse_baseline = col_has(st, 15);
    r.timelapse_baseline = col_text(st, 15);
    r.has_energy_kwh = col_has(st, 16);
    r.energy_kwh = sqlite3_column_double(st, 16);
    r.has_energy_cost = col_has(st, 17);
    r.energy_cost = sqlite3_column_double(st, 17);
    r.has_wear_cost = col_has(st, 18);
    r.wear_cost = sqlite3_column_double(st, 18);
    (*out)[archive_id].push_back(std::move(r));
  }
  sqlite3_finalize(st);
}

bool run_is_newer(const ScopedRun &a, const ScopedRun &b) {
  if (a.has_started_at != b.has_started_at) return a.has_started_at;
  const std::string a_when =
      !a.started_at.empty() ? a.started_at : (!a.created_at.empty() ? a.created_at : std::string());
  const std::string b_when =
      !b.started_at.empty() ? b.started_at : (!b.created_at.empty() ? b.created_at : std::string());
  if (a_when != b_when) return a_when > b_when;
  return a.id > b.id;
}

struct ScopedArchiveView {
  const ScopedRun *run = nullptr;
  const ScopedRun *shown = nullptr;
  std::set<std::string> hidden_photos;
  bool has_hidden_timelapse = false;
  std::string hidden_timelapse;
};

bool compute_scoped_archive_view(const cJSON *data, const std::vector<ScopedRun> &runs,
                                 const ProjectsPrinterScope &scope, ScopedArchiveView *view) {
  *view = ScopedArchiveView{};
  bool archive_has_printer = false;
  int64_t archive_printer = 0;
  const cJSON *pj = cJSON_GetObjectItemCaseSensitive(data, "printer_id");
  if (pj != nullptr && cJSON_IsNumber(pj)) {
    archive_has_printer = true;
    archive_printer = static_cast<int64_t>(pj->valuedouble);
  }
  const bool archive_inside = scope_allows_printer(scope, archive_has_printer, archive_printer);
  std::vector<const ScopedRun *> inside, outside;
  for (const auto &r : runs) {
    if (scope_allows_printer(scope, r.has_printer, r.printer_id)) inside.push_back(&r);
    else outside.push_back(&r);
  }
  if (archive_inside && outside.empty()) return false;

  std::set<std::string> shown_photos;
  for (const ScopedRun *r : inside) {
    if (!r->has_photos) continue;
    std::vector<std::string> list;
    if (!photos_from_text(r->photos_raw, &list)) continue;
    for (const auto &p : list) shown_photos.insert(p);
  }
  for (const ScopedRun *r : outside) {
    if (!r->has_photos) continue;
    std::vector<std::string> list;
    if (!photos_from_text(r->photos_raw, &list)) continue;
    for (const auto &p : list) {
      if (shown_photos.count(p) == 0) view->hidden_photos.insert(p);
    }
  }
  if (!archive_inside) {
    std::set<std::string> on_runs;
    for (const auto &r : runs) {
      if (!r.has_photos) continue;
      std::vector<std::string> list;
      if (!photos_from_text(r.photos_raw, &list)) continue;
      for (const auto &p : list) on_runs.insert(p);
    }
    std::vector<std::string> archive_photos;
    response_photos(data, &archive_photos);
    for (const auto &p : archive_photos) {
      if (on_runs.count(p) == 0 && p.rfind("finish_", 0) == 0) view->hidden_photos.insert(p);
    }
  }

  const cJSON *tj = cJSON_GetObjectItemCaseSensitive(data, "timelapse_path");
  const bool has_archive_timelapse =
      tj != nullptr && cJSON_IsString(tj) && tj->valuestring != nullptr && tj->valuestring[0] != '\0';
  if (has_archive_timelapse) {
    const std::string archive_timelapse = tj->valuestring;
    bool any_holder = false, any_holder_allowed = false;
    for (const auto &r : runs) {
      if (r.has_timelapse_path && r.timelapse_path == archive_timelapse) {
        any_holder = true;
        if (scope_allows_printer(scope, r.has_printer, r.printer_id)) any_holder_allowed = true;
      }
    }
    if (any_holder) {
      if (!any_holder_allowed) {
        view->has_hidden_timelapse = true;
        view->hidden_timelapse = archive_timelapse;
      }
    } else if (!archive_inside) {
      view->has_hidden_timelapse = true;
      view->hidden_timelapse = archive_timelapse;
    }
  }

  std::vector<const ScopedRun *> all;
  all.reserve(runs.size());
  for (const auto &r : runs) all.push_back(&r);
  auto latest = [](const std::vector<const ScopedRun *> &of) -> const ScopedRun * {
    const ScopedRun *best = nullptr;
    for (const ScopedRun *r : of) {
      if (best == nullptr || run_is_newer(*r, *best)) best = r;
    }
    return best;
  };
  const ScopedRun *newest = all.empty() ? nullptr : latest(all);
  const ScopedRun *run = nullptr;
  const ScopedRun *shown = nullptr;
  const bool newest_allowed =
      newest == nullptr || scope_allows_printer(scope, newest->has_printer, newest->printer_id);
  if (!archive_inside || (newest != nullptr && !newest_allowed)) {
    std::vector<const ScopedRun *> theirs;
    for (const auto &r : runs) {
      if (r.has_printer && scope_allows_printer(scope, true, r.printer_id)) theirs.push_back(&r);
    }
    if (!theirs.empty()) {
      run = latest(theirs);
      shown = run;
    }
  } else if (newest != nullptr) {
    shown = newest;
  }
  view->run = run;
  view->shown = shown;
  return true;
}

void json_replace_item(cJSON *o, const char *key, cJSON *item) {
  cJSON_DeleteItemFromObjectCaseSensitive(o, key);
  if (item != nullptr) cJSON_AddItemToObject(o, key, item);
  else cJSON_AddNullToObject(o, key);
}

void json_set_null(cJSON *o, const char *key) { json_replace_item(o, key, nullptr); }

void json_set_number(cJSON *o, const char *key, double v) {
  json_replace_item(o, key, cJSON_CreateNumber(v));
}

void json_set_bool(cJSON *o, const char *key, bool v) {
  json_replace_item(o, key, cJSON_CreateBool(v ? 1 : 0));
}

void json_set_string(cJSON *o, const char *key, const std::string &v) {
  json_replace_item(o, key, cJSON_CreateString(v.c_str()));
}

void json_set_string_array(cJSON *o, const char *key, const std::vector<std::string> &values) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) {
    json_set_null(o, key);
    return;
  }
  for (const auto &v : values) {
    cJSON *it = cJSON_CreateString(v.c_str());
    if (it != nullptr) cJSON_AddItemToArray(arr, it);
  }
  json_replace_item(o, key, arr);
}

void apply_scoped_archive_view(cJSON *data, const ScopedArchiveView &view) {
  if (view.run != nullptr) {
    const ScopedRun &r = *view.run;
    json_set_number(data, "run_id", static_cast<double>(r.id));
    if (r.has_printer) json_set_number(data, "printer_id", static_cast<double>(r.printer_id));
    if (r.has_status) json_set_string(data, "status", r.status); else json_set_null(data, "status");
    if (r.has_started_at) json_set_string(data, "started_at", to_iso_datetime(r.started_at));
    else json_set_null(data, "started_at");
    if (r.has_completed_at) json_set_string(data, "completed_at", to_iso_datetime(r.completed_at));
    else json_set_null(data, "completed_at");
    if (r.has_plate_id) json_set_number(data, "plate_id", static_cast<double>(r.plate_id));
    if (r.has_failure_reason) json_set_string(data, "failure_reason", r.failure_reason);
    else json_set_null(data, "failure_reason");
    if (r.has_user_verdict) json_set_string(data, "user_verdict", r.user_verdict);
    else json_set_null(data, "user_verdict");
    if (r.has_user_verdict_source) json_set_string(data, "user_verdict_source", r.user_verdict_source);
    else json_set_null(data, "user_verdict_source");
    if (r.has_user_verdict_at) json_set_string(data, "user_verdict_at", to_iso_datetime(r.user_verdict_at));
    else json_set_null(data, "user_verdict_at");
    if (r.has_confirm_requested) json_set_bool(data, "confirm_requested", r.confirm_requested);
    const bool owns_media = r.has_photos || r.has_timelapse_path || r.has_timelapse_baseline;
    if (owns_media) {
      if (r.has_timelapse_path) json_set_string(data, "timelapse_path", r.timelapse_path);
      else json_set_null(data, "timelapse_path");
    }
    if (r.has_photos) {
      std::vector<std::string> photos;
      const bool valid = photos_from_text(r.photos_raw, &photos);
      if (valid && !photos.empty()) json_set_string_array(data, "photos", photos);
      else json_set_null(data, "photos");
    }
  }
  json_set_null(data, "actual_time_seconds");
  json_set_null(data, "time_estimate_seconds");
  json_set_null(data, "time_accuracy");
  if (view.shown != nullptr && view.shown->has_energy_kwh) {
    json_set_number(data, "energy_kwh", view.shown->energy_kwh);
  } else {
    json_set_null(data, "energy_kwh");
  }
  if (view.shown != nullptr && view.shown->has_energy_cost) {
    json_set_number(data, "energy_cost", view.shown->energy_cost);
  } else {
    json_set_null(data, "energy_cost");
  }
  if (view.shown != nullptr && view.shown->has_wear_cost) {
    json_set_number(data, "wear_cost", view.shown->wear_cost);
  } else {
    json_set_null(data, "wear_cost");
  }
  if (view.has_hidden_timelapse) {
    const cJSON *tj = cJSON_GetObjectItemCaseSensitive(data, "timelapse_path");
    if (tj != nullptr && cJSON_IsString(tj) && tj->valuestring != nullptr &&
        view.hidden_timelapse == tj->valuestring) {
      json_set_null(data, "timelapse_path");
    }
    int timelapse_count = 0;
    const cJSON *tc = cJSON_GetObjectItemCaseSensitive(data, "timelapse_count");
    if (tc != nullptr && cJSON_IsNumber(tc)) timelapse_count = static_cast<int>(tc->valuedouble);
    json_set_number(data, "timelapse_count", static_cast<double>(timelapse_count > 0 ? timelapse_count - 1 : 0));
  }
  const cJSON *photos = cJSON_GetObjectItemCaseSensitive(data, "photos");
  if (photos != nullptr && cJSON_IsArray(photos) && cJSON_GetArraySize(photos) > 0) {
    std::vector<std::string> kept;
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, photos) {
      const std::string p = scoped_photo_str(it);
      if (view.hidden_photos.count(p) == 0) kept.push_back(p);
    }
    if (!kept.empty()) json_set_string_array(data, "photos", kept);
    else json_set_null(data, "photos");
  }
}

}  // namespace

esp_err_t bam_projects_init(const char *data_dir) {
  s_data_dir = data_dir != nullptr ? data_dir : "";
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

cJSON *bam_projects_templates_json(int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  sqlite3_stmt *st = nullptr;
  const std::string sql = std::string(kProjectsSelect) + " WHERE is_template = 1 ORDER BY name;";
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Templates query failed", status);
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) {
    sqlite3_finalize(st);
    return status_error(500, "out of memory", status);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    ProjectRow p;
    load_project_row(st, p);
    double archive_count = 0;
    sqlite3_stmt *cst = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM print_archives WHERE project_id = ?1 AND deleted_at IS NULL;",
                           -1, &cst, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(cst, 1, p.id);
      if (sqlite3_step(cst) == SQLITE_ROW) archive_count = sqlite3_column_double(cst, 0);
      sqlite3_finalize(cst);
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) continue;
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
    cJSON_AddNumberToObject(o, "total_items", 0);
    cJSON_AddNumberToObject(o, "completed_count", 0);
    cJSON_AddNumberToObject(o, "failed_count", 0);
    cJSON_AddNumberToObject(o, "queue_count", 0);
    cJSON_AddNullToObject(o, "progress_percent");
    cJSON_AddNullToObject(o, "parent_id");
    cJSON_AddNumberToObject(o, "child_count", 0);
    cJSON_AddItemToObject(o, "archives", cJSON_CreateArray());
    add_nullable_str(o, "url", p.has_url, p.url);
    add_nullable_str(o, "cover_image_filename", p.has_cover, p.cover);
    cJSON_AddItemToArray(arr, o);
  }
  sqlite3_finalize(st);
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_projects_from_template_json(int64_t template_id, const char *name, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow tpl;
  if (!fetch_project_locked(db, template_id, &tpl)) return status_error(404, "Template not found", status);
  if (!tpl.is_template) return status_error(400, "Project is not a template", status);
  std::string new_name;
  if (name != nullptr && name[0] != '\0') new_name = name;
  else new_name = replace_all_str(tpl.name, " (Template)", "");
  bool ok = false;
  const int64_t new_id = project_copy_insert_locked(db, tpl, new_name, false, tpl.id, &ok);
  if (!ok) return status_error(500, "Project creation failed", status);
  ProjectRow fresh;
  if (!fetch_project_locked(db, new_id, &fresh)) return status_error(500, "Project creation failed", status);
  cJSON *resp = full_json_locked(db, fresh);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_create_template_json(int64_t project_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow src;
  if (!fetch_project_locked(db, project_id, &src)) return status_error(404, "Project not found", status);
  bool ok = false;
  const int64_t new_id = project_copy_insert_locked(db, src, src.name + " (Template)", true, src.id, &ok);
  if (!ok) return status_error(500, "Project creation failed", status);
  ProjectRow fresh;
  if (!fetch_project_locked(db, new_id, &fresh)) return status_error(500, "Project creation failed", status);
  cJSON *resp = full_json_locked(db, fresh);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_bom_list_json(int64_t project_id, const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, project_id, name, quantity_needed, quantity_acquired, unit_price, sourcing_url, archive_id, "
      "stl_filename, remarks, sort_order, created_at, updated_at FROM project_bom_items "
      "WHERE project_id = ?1 ORDER BY sort_order, id;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "BOM query failed", status);
  }
  sqlite3_bind_int64(st, 1, project_id);
  std::vector<BomRow> rows;
  while (sqlite3_step(st) == SQLITE_ROW) {
    BomRow r;
    r.id = sqlite3_column_int64(st, 0);
    r.project_id = sqlite3_column_int64(st, 1);
    r.name = col_text(st, 2);
    r.quantity_needed = sqlite3_column_int64(st, 3);
    r.quantity_acquired = sqlite3_column_int64(st, 4);
    r.has_unit_price = col_has(st, 5);
    r.unit_price = sqlite3_column_double(st, 5);
    r.has_sourcing_url = col_has(st, 6);
    r.sourcing_url = col_text(st, 6);
    r.has_archive_id = col_has(st, 7);
    r.archive_id = sqlite3_column_int64(st, 7);
    r.has_stl_filename = col_has(st, 8);
    r.stl_filename = col_text(st, 8);
    r.has_remarks = col_has(st, 9);
    r.remarks = col_text(st, 9);
    r.sort_order = sqlite3_column_int64(st, 10);
    r.created_at = col_text(st, 11);
    r.updated_at = col_text(st, 12);
    rows.push_back(r);
  }
  sqlite3_finalize(st);
  std::vector<int64_t> aids;
  for (const auto &r : rows) if (r.has_archive_id) aids.push_back(r.archive_id);
  std::map<int64_t, ArchiveNameInfo> names;
  visible_archive_names_locked(db, aids, actor, &names);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return status_error(500, "out of memory", status);
  for (const auto &r : rows) {
    cJSON *o = bom_json(r, names);
    if (o != nullptr) cJSON_AddItemToArray(arr, o);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_projects_bom_create_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                    int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = field(body, "name");
  if (name_j == nullptr || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  BomRow r;
  r.name = name_j->valuestring;
  const cJSON *it = field(body, "quantity_needed");
  if (it != nullptr) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    r.quantity_needed = static_cast<int64_t>(it->valuedouble);
  }
  it = field(body, "unit_price");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsNumber(it)) return status_error(422, "Invalid request", status);
    r.has_unit_price = true;
    r.unit_price = it->valuedouble;
  }
  const char *str_keys[] = {"sourcing_url", "stl_filename", "remarks"};
  bool *str_has[] = {&r.has_sourcing_url, &r.has_stl_filename, &r.has_remarks};
  std::string *str_val[] = {&r.sourcing_url, &r.stl_filename, &r.remarks};
  for (int i = 0; i < 3; i++) {
    it = field(body, str_keys[i]);
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      *str_has[i] = true;
      *str_val[i] = it->valuestring;
    }
  }
  it = field(body, "archive_id");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    const int64_t aid = static_cast<int64_t>(it->valuedouble);
    if (aid != 0) {
      r.has_archive_id = true;
      r.archive_id = aid;
    }
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  if (r.has_archive_id) {
    std::map<int64_t, ArchiveNameInfo> names;
    visible_archive_names_locked(db, {r.archive_id}, actor, &names);
    if (names.count(r.archive_id) == 0) return status_error(400, "Archive not found", status);
  }
  int64_t max_order = 0;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(sort_order), 0) FROM project_bom_items WHERE project_id = ?1;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, project_id);
    if (sqlite3_step(st) == SQLITE_ROW) max_order = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  st = nullptr;
  const char *ins =
      "INSERT INTO project_bom_items (project_id, name, quantity_needed, quantity_acquired, unit_price, "
      "sourcing_url, archive_id, stl_filename, remarks, sort_order) "
      "VALUES (?1, ?2, ?3, 0, ?4, ?5, ?6, ?7, ?8, ?9);";
  if (sqlite3_prepare_v2(db, ins, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "BOM creation failed", status);
  }
  sqlite3_bind_int64(st, 1, project_id);
  sqlite3_bind_text(st, 2, r.name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 3, r.quantity_needed);
  if (r.has_unit_price) sqlite3_bind_double(st, 4, r.unit_price); else sqlite3_bind_null(st, 4);
  bind_opt_text(st, 5, r.has_sourcing_url, r.sourcing_url);
  bind_opt_int(st, 6, r.has_archive_id, r.archive_id);
  bind_opt_text(st, 7, r.has_stl_filename, r.stl_filename);
  bind_opt_text(st, 8, r.has_remarks, r.remarks);
  sqlite3_bind_int64(st, 9, max_order + 1);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "BOM creation failed", status);
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  BomRow fresh;
  if (!fetch_bom_row_locked(db, new_id, project_id, &fresh)) {
    return status_error(500, "BOM creation failed", status);
  }
  std::map<int64_t, ArchiveNameInfo> names;
  visible_archive_names_locked(db, {fresh.archive_id}, actor, &names);
  cJSON *resp = bom_json(fresh, names);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_bom_update_json(int64_t project_id, int64_t item_id, const cJSON *body,
                                    const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  bool has_name = false, has_qty = false, has_acq = false, has_price = false, has_src = false, has_stl = false,
       has_rem = false, has_aid = false;
  std::string name, src, stl, rem;
  int64_t qty = 0, acq = 0, aid = 0;
  double price = 0;
  const cJSON *it = field(body, "name");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_name = true;
    name = it->valuestring;
  }
  it = field(body, "quantity_needed");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_qty = true;
    qty = static_cast<int64_t>(it->valuedouble);
  }
  it = field(body, "quantity_acquired");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_acq = true;
    acq = static_cast<int64_t>(it->valuedouble);
  }
  it = field(body, "unit_price");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsNumber(it)) return status_error(422, "Invalid request", status);
    has_price = true;
    price = it->valuedouble;
  }
  it = field(body, "sourcing_url");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_src = true;
    src = it->valuestring;
  }
  it = field(body, "stl_filename");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_stl = true;
    stl = it->valuestring;
  }
  it = field(body, "remarks");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_rem = true;
    rem = it->valuestring;
  }
  it = field(body, "archive_id");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_aid = true;
    aid = static_cast<int64_t>(it->valuedouble);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  BomRow r;
  if (!fetch_bom_row_locked(db, item_id, project_id, &r)) {
    return status_error(404, "BOM item not found", status);
  }
  if (has_name) r.name = name;
  if (has_qty) r.quantity_needed = qty;
  if (has_acq) r.quantity_acquired = acq;
  if (has_price) {
    if (price == 0) {
      r.has_unit_price = false;
      r.unit_price = 0;
    } else {
      r.has_unit_price = true;
      r.unit_price = price;
    }
  }
  if (has_src) {
    r.has_sourcing_url = !src.empty();
    r.sourcing_url = r.has_sourcing_url ? src : "";
  }
  if (has_stl) {
    r.has_stl_filename = !stl.empty();
    r.stl_filename = r.has_stl_filename ? stl : "";
  }
  if (has_rem) {
    r.has_remarks = !rem.empty();
    r.remarks = r.has_remarks ? rem : "";
  }
  if (has_aid) {
    if (aid != 0) {
      std::map<int64_t, ArchiveNameInfo> names;
      visible_archive_names_locked(db, {aid}, actor, &names);
      if (names.count(aid) == 0) return status_error(400, "Archive not found", status);
      r.has_archive_id = true;
      r.archive_id = aid;
    } else {
      r.has_archive_id = false;
      r.archive_id = 0;
    }
  }
  const char *upd =
      "UPDATE project_bom_items SET name = ?1, quantity_needed = ?2, quantity_acquired = ?3, unit_price = ?4, "
      "sourcing_url = ?5, archive_id = ?6, stl_filename = ?7, remarks = ?8, updated_at = CURRENT_TIMESTAMP "
      "WHERE id = ?9 AND project_id = ?10;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, upd, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "BOM update failed", status);
  }
  sqlite3_bind_text(st, 1, r.name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, r.quantity_needed);
  sqlite3_bind_int64(st, 3, r.quantity_acquired);
  if (r.has_unit_price) sqlite3_bind_double(st, 4, r.unit_price); else sqlite3_bind_null(st, 4);
  bind_opt_text(st, 5, r.has_sourcing_url, r.sourcing_url);
  bind_opt_int(st, 6, r.has_archive_id, r.archive_id);
  bind_opt_text(st, 7, r.has_stl_filename, r.stl_filename);
  bind_opt_text(st, 8, r.has_remarks, r.remarks);
  sqlite3_bind_int64(st, 9, item_id);
  sqlite3_bind_int64(st, 10, project_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "BOM update failed", status);
  BomRow fresh;
  if (!fetch_bom_row_locked(db, item_id, project_id, &fresh)) {
    return status_error(404, "BOM item not found", status);
  }
  std::map<int64_t, ArchiveNameInfo> names;
  visible_archive_names_locked(db, {fresh.archive_id}, actor, &names);
  cJSON *resp = bom_json(fresh, names);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_bom_delete_json(int64_t project_id, int64_t item_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  BomRow r;
  if (!fetch_bom_row_locked(db, item_id, project_id, &r)) return status_error(404, "BOM item not found", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM project_bom_items WHERE id = ?1 AND project_id = ?2;", -1, &st, nullptr) !=
      SQLITE_OK) {
    return status_error(500, "BOM delete failed", status);
  }
  sqlite3_bind_int64(st, 1, item_id);
  sqlite3_bind_int64(st, 2, project_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "BOM delete failed", status);
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "success");
    cJSON_AddStringToObject(o, "message", "BOM item deleted");
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_projects_add_archives_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                      int *status) {
  if (status != nullptr) *status = 500;
  std::vector<int64_t> ids;
  if (!parse_id_list_body(body, "archive_ids", &ids)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  const std::vector<int64_t> editable = editable_ids_locked(
      db, "print_archives", ids, actor, actor != nullptr && actor->archives_update_all,
      actor != nullptr && actor->archives_update_own);
  for (const int64_t aid : editable) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_archives SET project_id = ?1 WHERE id = ?2;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, project_id);
      sqlite3_bind_int64(st, 2, aid);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    char msg[96];
    std::snprintf(msg, sizeof(msg), "Added %u archives to project", static_cast<unsigned>(editable.size()));
    cJSON_AddStringToObject(o, "message", msg);
    cJSON_AddNumberToObject(o, "count", static_cast<double>(editable.size()));
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_projects_remove_archives_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                         int *status) {
  if (status != nullptr) *status = 500;
  std::vector<int64_t> ids;
  if (!parse_id_list_body(body, "archive_ids", &ids)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  const std::vector<int64_t> editable = editable_ids_locked(
      db, "print_archives", ids, actor, actor != nullptr && actor->archives_update_all,
      actor != nullptr && actor->archives_update_own);
  size_t count = 0;
  for (const int64_t aid : editable) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT project_id FROM print_archives WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, aid);
      if (sqlite3_step(st) == SQLITE_ROW && col_has(st, 0) && sqlite3_column_int64(st, 0) == project_id) {
        count++;
        sqlite3_finalize(st);
        st = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE print_archives SET project_id = NULL WHERE id = ?1;", -1, &st, nullptr) ==
            SQLITE_OK) {
          sqlite3_bind_int64(st, 1, aid);
          sqlite3_step(st);
        }
      }
      if (st != nullptr) sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    char msg[96];
    std::snprintf(msg, sizeof(msg), "Removed %u archives from project", static_cast<unsigned>(count));
    cJSON_AddStringToObject(o, "message", msg);
    cJSON_AddNumberToObject(o, "count", static_cast<double>(count));
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_projects_add_queue_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                   int *status) {
  if (status != nullptr) *status = 500;
  std::vector<int64_t> ids;
  if (!parse_id_list_body(body, "queue_item_ids", &ids)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  const std::vector<int64_t> editable = editable_ids_locked(
      db, "print_queue", ids, actor, actor != nullptr && actor->queue_update_all,
      actor != nullptr && actor->queue_update_own);
  for (const int64_t qid : editable) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_queue SET project_id = ?1 WHERE id = ?2;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, project_id);
      sqlite3_bind_int64(st, 2, qid);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    char msg[96];
    std::snprintf(msg, sizeof(msg), "Added %u queue items to project", static_cast<unsigned>(editable.size()));
    cJSON_AddStringToObject(o, "message", msg);
    cJSON_AddNumberToObject(o, "count", static_cast<double>(editable.size()));
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_projects_upload_cover_json(int64_t project_id, const uint8_t *data, size_t len, const char *filename,
                                      int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  const std::string original = (filename != nullptr && filename[0] != '\0') ? filename : "cover";
  const std::string ext = project_lower_ext(original);
  if (!project_is_allowed_ext(ext)) {
    return status_error(400, "Cover image must be one of ['.gif', '.jpeg', '.jpg', '.png', '.webp']", status);
  }
  const std::string dir = project_cover_dir(project_id);
  if (!project_make_dirs(dir)) return status_error(500, "Failed to save cover image", status);
  if (pr.has_cover && !pr.cover.empty()) unlink((dir + "/" + pr.cover).c_str());
  const std::string new_name = "cover_" + random_hex(16) + ext;
  if (!project_write_file(dir + "/" + new_name, data, len)) {
    return status_error(500, "Failed to save cover image", status);
  }
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE projects SET cover_image_filename = ?1, updated_at = CURRENT_TIMESTAMP "
                             "WHERE id = ?2;", -1, &st, nullptr) != SQLITE_OK) {
    unlink((dir + "/" + new_name).c_str());
    return status_error(500, "Failed to save cover image", status);
  }
  sqlite3_bind_text(st, 1, new_name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, project_id);
  sqlite3_step(st);
  sqlite3_finalize(st);
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "success");
    cJSON_AddStringToObject(o, "filename", new_name.c_str());
    cJSON_AddNumberToObject(o, "size", static_cast<double>(len));
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_projects_get_cover(int64_t project_id, std::string *bytes, std::string *content_type, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  if (!pr.has_cover || pr.cover.empty()) return status_error(404, "No cover image set", status);
  const std::string path = project_cover_dir(project_id) + "/" + pr.cover;
  if (!project_read_file(path, bytes)) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE projects SET cover_image_filename = NULL, updated_at = CURRENT_TIMESTAMP "
                               "WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, project_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    return status_error(404, "Cover image file not found", status);
  }
  const std::string ext = project_lower_ext(pr.cover);
  if (ext == ".jpg" || ext == ".jpeg") *content_type = "image/jpeg";
  else if (ext == ".png") *content_type = "image/png";
  else if (ext == ".gif") *content_type = "image/gif";
  else if (ext == ".webp") *content_type = "image/webp";
  else *content_type = "application/octet-stream";
  if (status != nullptr) *status = 200;
  return nullptr;
}

cJSON *bam_projects_delete_cover_json(int64_t project_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  if (pr.has_cover && !pr.cover.empty()) {
    unlink((project_cover_dir(project_id) + "/" + pr.cover).c_str());
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE projects SET cover_image_filename = NULL, updated_at = CURRENT_TIMESTAMP "
                               "WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, project_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "status", "success");
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_projects_archives_json(int64_t project_id, int64_t limit, int64_t offset,
                                  const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  std::vector<int64_t> ids;
  std::map<int64_t, std::vector<ScopedRun>> runs_by_archive;
  ProjectsPrinterScope scope;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, "Storage not ready", status);
    ProjectRow pr;
    if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
    int64_t uid = 0;
    const int mode = project_scope_mode(actor, actor != nullptr && actor->archives_read_all,
                                        actor != nullptr && actor->archives_read_own, &uid);
    scope = projects_printer_scope_locked(actor);
    if (mode != 0) {
      std::string sql =
          "SELECT id FROM print_archives WHERE project_id = ?1 AND deleted_at IS NULL";
      if (mode == 2) sql += " AND created_by_id = ?2";
      const std::string scope_clause = archive_scope_where(scope, "", true);
      if (!scope_clause.empty()) sql += " AND " + scope_clause;
      sql += " ORDER BY created_at DESC, id DESC LIMIT ?";
      sql += mode == 2 ? "3 OFFSET ?4;" : "2 OFFSET ?3;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        return status_error(500, "Archives query failed", status);
      }
      sqlite3_bind_int64(st, 1, project_id);
      int idx = 2;
      if (mode == 2) sqlite3_bind_int64(st, idx++, uid);
      sqlite3_bind_int64(st, idx++, limit);
      sqlite3_bind_int64(st, idx++, offset);
      while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
    if (!scope.unrestricted && !ids.empty()) load_scoped_runs_locked(db, ids, &runs_by_archive);
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return status_error(500, "out of memory", status);
  const std::vector<ScopedRun> no_runs;
  for (const int64_t id : ids) {
    int st = 500;
    cJSON *o = bam_archives_get_json(id, &st);
    if (st == 200 && o != nullptr) {
      if (!scope.unrestricted) {
        const auto it = runs_by_archive.find(id);
        const std::vector<ScopedRun> &runs = it != runs_by_archive.end() ? it->second : no_runs;
        ScopedArchiveView view;
        if (compute_scoped_archive_view(o, runs, scope, &view)) apply_scoped_archive_view(o, view);
      }
      cJSON_AddItemToArray(arr, o);
    } else {
      cJSON_Delete(o);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_projects_queue_json(int64_t project_id, const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  std::vector<int64_t> ids;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, "Storage not ready", status);
    ProjectRow pr;
    if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
    int64_t uid = 0;
    const int mode = project_scope_mode(actor, actor != nullptr && actor->queue_read_all,
                                        actor != nullptr && actor->queue_read_own, &uid);
    const ProjectsPrinterScope scope = projects_printer_scope_locked(actor);
    if (mode != 0) {
      std::string sql = "SELECT id FROM print_queue WHERE project_id = ?1";
      if (mode == 2) sql += " AND created_by_id = ?2";
      const std::string scope_clause = printer_scope_where(scope, "printer_id", false);
      if (!scope_clause.empty()) sql += " AND " + scope_clause;
      sql += " ORDER BY position, id;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        return status_error(500, "Queue query failed", status);
      }
      sqlite3_bind_int64(st, 1, project_id);
      if (mode == 2) sqlite3_bind_int64(st, 2, uid);
      while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return status_error(500, "out of memory", status);
  for (const int64_t id : ids) {
    int st = 500;
    cJSON *o = bam_queue_get_json(id, &st);
    if (st == 200 && o != nullptr) cJSON_AddItemToArray(arr, o);
    else cJSON_Delete(o);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

struct ProgressFile {
  int64_t id = 0;
  std::string hash, filename;
};

struct ProgressCounts {
  int completed = 0, failed = 0, rejected = 0, queued = 0, printing = 0;
};

cJSON *bam_projects_file_progress_json(int64_t project_id, const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow pr;
  if (!fetch_project_locked(db, project_id, &pr)) return status_error(404, "Project not found", status);
  std::vector<ProgressFile> files;
  {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT f.id, f.file_hash, f.filename FROM library_files f "
        "JOIN library_folders fo ON fo.id = f.folder_id "
        "WHERE fo.project_id = ?1 AND f.deleted_at IS NULL ORDER BY f.id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "File progress query failed", status);
    }
    sqlite3_bind_int64(st, 1, project_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
      ProgressFile f;
      f.id = sqlite3_column_int64(st, 0);
      if (col_has(st, 1)) f.hash = col_text(st, 1);
      f.filename = col_text(st, 2);
      files.push_back(f);
    }
    sqlite3_finalize(st);
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return status_error(500, "out of memory", status);
  if (files.empty()) {
    if (status != nullptr) *status = 200;
    return arr;
  }
  std::set<int64_t> by_id;
  std::map<std::string, int64_t> by_hash, by_name;
  for (const auto &f : files) {
    by_id.insert(f.id);
    if (!f.hash.empty() && by_hash.count(f.hash) == 0) by_hash[f.hash] = f.id;
    if (by_name.count(f.filename) == 0) by_name[f.filename] = f.id;
  }
  auto resolve = [&](int64_t id1, int64_t id2, const std::string &h1, const std::string &h2,
                     const std::string &fname) -> int64_t {
    if (id1 > 0 && by_id.count(id1) != 0) return id1;
    if (id2 > 0 && by_id.count(id2) != 0) return id2;
    if (!h1.empty()) {
      const auto it = by_hash.find(h1);
      if (it != by_hash.end()) return it->second;
    }
    if (!h2.empty()) {
      const auto it = by_hash.find(h2);
      if (it != by_hash.end()) return it->second;
    }
    if (!fname.empty()) {
      const auto it = by_name.find(fname);
      if (it != by_name.end()) return it->second;
    }
    return 0;
  };
  std::map<int64_t, ProgressCounts> counts;
  {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT a.library_file_id, a.content_hash, a.filename, "
        "COALESCE(SUM(CASE WHEN e.status = 'completed' AND (e.user_verdict IS NULL OR e.user_verdict != 'reject') "
        "THEN 1 ELSE 0 END), 0), "
        "COALESCE(SUM(CASE WHEN e.status IN ('failed','aborted','cancelled','stopped') THEN 1 ELSE 0 END), 0), "
        "COALESCE(SUM(CASE WHEN e.status = 'completed' AND e.user_verdict = 'reject' THEN 1 ELSE 0 END), 0) "
        "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
        "WHERE a.project_id = ?1 AND a.deleted_at IS NULL "
        "AND (e.status = 'completed' OR e.status IN ('failed','aborted','cancelled','stopped')) "
        "GROUP BY a.library_file_id, a.content_hash, a.filename;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, project_id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const int64_t aid = col_has(st, 0) ? sqlite3_column_int64(st, 0) : 0;
        const std::string hash = col_has(st, 1) ? col_text(st, 1) : "";
        const std::string fname = col_has(st, 2) ? col_text(st, 2) : "";
        const int64_t fid = resolve(aid, 0, hash, "", fname);
        if (fid <= 0) continue;
        auto &c = counts[fid];
        c.completed += static_cast<int>(sqlite3_column_int64(st, 3));
        c.failed += static_cast<int>(sqlite3_column_int64(st, 4));
        c.rejected += static_cast<int>(sqlite3_column_int64(st, 5));
      }
      sqlite3_finalize(st);
    }
  }
  int64_t q_uid = 0;
  const int qmode = project_scope_mode(actor, actor != nullptr && actor->queue_read_all,
                                       actor != nullptr && actor->queue_read_own, &q_uid);
  if (qmode != 0) {
    const ProjectsPrinterScope scope = projects_printer_scope_locked(actor);
    std::string sql =
        "SELECT q.library_file_id, q.created_by_id, lf.file_hash, lf.filename, a.library_file_id, "
        "a.content_hash, a.filename, q.status FROM print_queue q "
        "LEFT JOIN library_files lf ON lf.id = q.library_file_id "
        "LEFT JOIN print_archives a ON a.id = q.archive_id "
        "WHERE q.status IN ('pending', 'printing') AND (q.project_id = ?1 OR q.library_file_id IN (";
    for (size_t i = 0; i < files.size(); i++) sql += i == 0 ? "?" : ",?";
    sql += "))";
    const std::string scope_clause = printer_scope_where(scope, "q.printer_id", false);
    if (!scope_clause.empty()) sql += " AND " + scope_clause;
    sql += ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, project_id);
      int idx = 2;
      for (const auto &f : files) sqlite3_bind_int64(st, idx++, f.id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        if (qmode == 2) {
          if (!col_has(st, 1) || sqlite3_column_int64(st, 1) != q_uid) continue;
        }
        const int64_t item_file = col_has(st, 0) ? sqlite3_column_int64(st, 0) : 0;
        const std::string item_hash = col_has(st, 2) ? col_text(st, 2) : "";
        const std::string item_fname = col_has(st, 3) ? col_text(st, 3) : "";
        const int64_t arch_file = col_has(st, 4) ? sqlite3_column_int64(st, 4) : 0;
        const std::string arch_hash = col_has(st, 5) ? col_text(st, 5) : "";
        const std::string arch_fname = col_has(st, 6) ? col_text(st, 6) : "";
        const std::string fname = !item_fname.empty() ? item_fname : arch_fname;
        const int64_t fid = resolve(item_file, arch_file, item_hash, arch_hash, fname);
        if (fid <= 0) continue;
        const std::string status = col_text(st, 7);
        auto &c = counts[fid];
        if (status == "pending") c.queued++;
        else if (status == "printing") c.printing++;
      }
      sqlite3_finalize(st);
    }
  }
  for (const auto &kv : counts) {
    const auto &c = kv.second;
    if (c.completed == 0 && c.failed == 0 && c.rejected == 0 && c.queued == 0 && c.printing == 0) continue;
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) continue;
    cJSON_AddNumberToObject(o, "file_id", static_cast<double>(kv.first));
    cJSON_AddNumberToObject(o, "completed_count", c.completed);
    cJSON_AddNumberToObject(o, "queued_count", c.queued);
    cJSON_AddNumberToObject(o, "printing_count", c.printing);
    cJSON_AddNumberToObject(o, "failed_count", c.failed);
    cJSON_AddNumberToObject(o, "rejected_count", c.rejected);
    cJSON_AddItemToArray(arr, o);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

struct TimelineItem {
  std::string sort_key;
  cJSON *obj = nullptr;
};

cJSON *bam_projects_timeline_json(int64_t project_id, int64_t limit, const bam_projects_actor_t *actor,
                                  int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow project;
  if (!fetch_project_locked(db, project_id, &project)) return status_error(404, "Project not found", status);
  std::vector<TimelineItem> items;
  auto push_event = [&](const std::string &sort_key, const char *type, const std::string &raw_ts, const char *title,
                        bool has_desc, const std::string &desc, cJSON *metadata) {
    cJSON *o = timeline_event_json(type, raw_ts, title, has_desc, desc, metadata);
    if (o != nullptr) items.push_back({sort_key, o});
  };
  std::string created_raw = project.created_at;
  push_event(created_raw, "project_created", created_raw, "Project created", true,
             "Project '" + project.name + "' was created", nullptr);

  const ProjectsPrinterScope scope = projects_printer_scope_locked(actor);
  int64_t a_uid = 0;
  const int amode = project_scope_mode(actor, actor != nullptr && actor->archives_read_all,
                                       actor != nullptr && actor->archives_read_own, &a_uid);
  if (amode != 0) {
    {
      std::string sql =
          "SELECT e.archive_id, e.print_name, e.status, e.completed_at, e.created_at, e.duration_seconds, "
          "e.filament_used_grams, a.print_name AS archive_name "
          "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
          "WHERE a.project_id = ?1 AND a.deleted_at IS NULL AND e.status IN ('completed', 'failed') "
          "AND (e.user_verdict IS NULL OR e.user_verdict != 'reject')";
      if (amode == 2) sql += " AND a.created_by_id = ?2";
      const std::string archive_clause = archive_scope_where(scope, "a.", true);
      if (!archive_clause.empty()) sql += " AND " + archive_clause;
      const std::string run_clause = printer_scope_where(scope, "e.printer_id", false);
      if (!run_clause.empty()) sql += " AND " + run_clause;
      sql += " ORDER BY COALESCE(e.completed_at, e.created_at) DESC, e.id DESC LIMIT ?";
      sql += amode == 2 ? "3;" : "2;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, project_id);
        int idx = 2;
        if (amode == 2) sqlite3_bind_int64(st, idx++, a_uid);
        sqlite3_bind_int64(st, idx, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
          const int64_t aid = sqlite3_column_int64(st, 0);
          const std::string run_name = col_has(st, 1) ? col_text(st, 1) : "";
          const std::string status = col_text(st, 2);
          const std::string when = col_has(st, 3) ? col_text(st, 3) : col_text(st, 4);
          const double duration = col_has(st, 5) ? sqlite3_column_double(st, 5) : 0.0;
          const double grams = col_has(st, 6) ? sqlite3_column_double(st, 6) : 0.0;
          const std::string archive_name = col_has(st, 7) ? col_text(st, 7) : "";
          const std::string name = !run_name.empty() ? run_name : archive_name;
          if (status == "completed") {
            cJSON *meta = cJSON_CreateObject();
            if (meta != nullptr) {
              cJSON_AddNumberToObject(meta, "archive_id", static_cast<double>(aid));
              cJSON_AddNumberToObject(meta, "print_time_hours", round_to(duration / 3600.0, 2));
              cJSON_AddNumberToObject(meta, "filament_grams", round_to(grams, 1));
            }
            push_event(when, "print_completed", when, "Print completed", !name.empty(), name, meta);
          } else {
            cJSON *meta = cJSON_CreateObject();
            if (meta != nullptr) cJSON_AddNumberToObject(meta, "archive_id", static_cast<double>(aid));
            push_event(when, "print_failed", when, "Print failed", !name.empty(), name, meta);
          }
        }
        sqlite3_finalize(st);
      }
    }
    {
      std::string sql =
          "SELECT a.id, a.print_name, a.status, a.completed_at, a.created_at, a.print_time_seconds, "
          "a.filament_used_grams FROM print_archives a "
          "WHERE a.project_id = ?1 AND a.deleted_at IS NULL "
          "AND NOT EXISTS (SELECT 1 FROM print_log_entries e WHERE e.archive_id = a.id)";
      if (amode == 2) sql += " AND a.created_by_id = ?2";
      const std::string legacy_clause = archive_scope_where(scope, "a.", false);
      if (!legacy_clause.empty()) sql += " AND " + legacy_clause;
      sql += " ORDER BY a.created_at DESC LIMIT ?";
      sql += amode == 2 ? "3;" : "2;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, project_id);
        int idx = 2;
        if (amode == 2) sqlite3_bind_int64(st, idx++, a_uid);
        sqlite3_bind_int64(st, idx, limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
          const int64_t aid = sqlite3_column_int64(st, 0);
          const std::string name = col_has(st, 1) ? col_text(st, 1) : "";
          const std::string astatus = col_text(st, 2);
          const std::string when = col_has(st, 3) ? col_text(st, 3) : col_text(st, 4);
          const double secs = col_has(st, 5) ? sqlite3_column_double(st, 5) : 0.0;
          const double grams = col_has(st, 6) ? sqlite3_column_double(st, 6) : 0.0;
          if (astatus == "completed") {
            cJSON *meta = cJSON_CreateObject();
            if (meta != nullptr) {
              cJSON_AddNumberToObject(meta, "archive_id", static_cast<double>(aid));
              cJSON_AddNumberToObject(meta, "print_time_hours", round_to(secs / 3600.0, 2));
              cJSON_AddNumberToObject(meta, "filament_grams", round_to(grams, 1));
            }
            push_event(when, "print_completed", when, "Print completed", !name.empty(), name, meta);
          } else if (astatus == "failed") {
            cJSON *meta = cJSON_CreateObject();
            if (meta != nullptr) cJSON_AddNumberToObject(meta, "archive_id", static_cast<double>(aid));
            push_event(when, "print_failed", when, "Print failed", !name.empty(), name, meta);
          }
        }
        sqlite3_finalize(st);
      }
    }
  }
  int64_t q_uid = 0;
  const int qmode = project_scope_mode(actor, actor != nullptr && actor->queue_read_all,
                                       actor != nullptr && actor->queue_read_own, &q_uid);
  if (qmode != 0) {
    std::string sql =
        "SELECT id, archive_id, library_file_id, status, started_at, created_at FROM print_queue "
        "WHERE project_id = ?1";
    if (qmode == 2) sql += " AND created_by_id = ?2";
    const std::string q_clause = printer_scope_where(scope, "printer_id", false);
    if (!q_clause.empty()) sql += " AND " + q_clause;
    sql += " ORDER BY created_at DESC, id DESC LIMIT ?";
    sql += qmode == 2 ? "3;" : "2;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, project_id);
      int idx = 2;
      if (qmode == 2) sqlite3_bind_int64(st, idx++, q_uid);
      sqlite3_bind_int64(st, idx, limit);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const int64_t qid = sqlite3_column_int64(st, 0);
        const int64_t archive_id = col_has(st, 1) ? sqlite3_column_int64(st, 1) : 0;
        const int64_t lib_id = col_has(st, 2) ? sqlite3_column_int64(st, 2) : 0;
        const std::string qstatus = col_text(st, 3);
        const std::string when = qstatus == "printing"
                                     ? (col_has(st, 4) ? col_text(st, 4) : col_text(st, 5))
                                     : col_text(st, 5);
        std::string name;
        const bool has_name = queue_item_display_name_locked(db, archive_id, lib_id, qid, &name);
        if (qstatus == "printing") {
          cJSON *meta = cJSON_CreateObject();
          if (meta != nullptr) cJSON_AddNumberToObject(meta, "queue_item_id", static_cast<double>(qid));
          push_event(when, "print_started", when, "Print started", has_name, name, meta);
        } else if (qstatus == "pending") {
          cJSON *meta = cJSON_CreateObject();
          if (meta != nullptr) cJSON_AddNumberToObject(meta, "queue_item_id", static_cast<double>(qid));
          push_event(when, "queued", when, "Added to queue", has_name, name, meta);
        }
      }
      sqlite3_finalize(st);
    }
  }
  std::stable_sort(items.begin(), items.end(),
                   [](const TimelineItem &a, const TimelineItem &b) { return a.sort_key > b.sort_key; });
  size_t take = items.size();
  if (limit >= 0) {
    take = static_cast<size_t>(limit) < items.size() ? static_cast<size_t>(limit) : items.size();
  } else {
    const size_t cut = static_cast<size_t>(-limit);
    take = items.size() > cut ? items.size() - cut : 0;
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) {
    for (auto &it : items) cJSON_Delete(it.obj);
    return status_error(500, "out of memory", status);
  }
  for (size_t i = 0; i < items.size(); i++) {
    if (i < take) cJSON_AddItemToArray(arr, items[i].obj);
    else cJSON_Delete(items[i].obj);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_projects_export_json(int64_t project_id, const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  ProjectRow p;
  if (!fetch_project_locked(db, project_id, &p)) return status_error(404, "Project not found", status);
  cJSON *resp = build_project_export_data_locked(db, p, actor, nullptr, status);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_projects_export_zip_json(int64_t project_id, const bam_projects_actor_t *actor, std::string *zip_bytes,
                                    std::string *filename, int *status) {
  if (status != nullptr) *status = 500;
  std::vector<std::pair<std::string, std::vector<uint8_t>>> files;
  cJSON *data = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, "Storage not ready", status);
    ProjectRow p;
    if (!fetch_project_locked(db, project_id, &p)) return status_error(404, "Project not found", status);
    data = build_project_export_data_locked(db, p, actor, &files, status);
    if (data == nullptr) return nullptr;
    char *printed = cJSON_PrintUnformatted(data);
    if (printed == nullptr) {
      cJSON_Delete(data);
      return status_error(500, "out of memory", status);
    }
    std::vector<std::pair<std::string, std::vector<uint8_t>>> entries;
    entries.push_back({"project.json", std::vector<uint8_t>(printed, printed + std::strlen(printed))});
    cJSON_free(printed);
    for (auto &f : files) entries.push_back(std::move(f));
    std::string safe;
    for (unsigned char c : p.name) {
      if (std::isalnum(c) || c == '-' || c == '_' || c == ' ') safe += static_cast<char>(c);
      else safe += '_';
    }
    const time_t now = time(nullptr);
    struct tm tmv = {};
    gmtime_r(&now, &tmv);
    char date_buf[16];
    std::strftime(date_buf, sizeof(date_buf), "%Y-%m-%d", &tmv);
    if (filename != nullptr) *filename = safe + "_" + date_buf + ".zip";
    std::vector<uint8_t> zip;
    if (!bamthreemf::build_zip_store(entries, &zip)) {
      cJSON_Delete(data);
      return status_error(500, "Export failed", status);
    }
    if (zip_bytes != nullptr) zip_bytes->assign(zip.begin(), zip.end());
  }
  cJSON_Delete(data);
  if (status != nullptr) *status = 200;
  return nullptr;
}

cJSON *bam_projects_import_json(const cJSON *body, const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  ProjectRow p;
  std::vector<ImportBom> bom;
  std::vector<std::string> folders;
  if (!import_parse_strict(body, &p, &bom, &folders)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr);
  std::vector<std::pair<std::string, std::vector<uint8_t>>> no_files;
  return import_commit_locked(db, p, bom, folders, no_files, actor, status);
}

cJSON *bam_projects_import_file_json(const uint8_t *data, size_t len, const char *filename,
                                     const bam_projects_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (filename == nullptr || filename[0] == '\0') return status_error(400, "No filename provided", status);
  std::string lower = filename;
  for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  std::vector<std::pair<std::string, std::vector<uint8_t>>> zip_files;
  cJSON *parsed = nullptr;
  if (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".zip") == 0) {
    std::vector<bamthreemf::ZipMember> members;
    if (!bamthreemf::zip_read_all(data, len, 16UL * 1024UL * 1024UL, 32UL * 1024UL * 1024UL, &members)) {
      return status_error(400, "Invalid ZIP file", status);
    }
    const bamthreemf::ZipMember *pj = nullptr;
    for (const auto &m : members) {
      if (!m.is_directory && m.name == "project.json") pj = &m;
    }
    if (pj == nullptr) return status_error(400, "ZIP must contain project.json", status);
    parsed = cJSON_ParseWithLength(reinterpret_cast<const char *>(pj->data.data()), pj->data.size());
    if (parsed == nullptr) return status_error(400, "Invalid JSON file", status);
    for (const auto &m : members) {
      if (!m.is_directory && m.name.compare(0, 6, "files/") == 0) zip_files.push_back({m.name, m.data});
    }
  } else if (lower.size() >= 5 && lower.compare(lower.size() - 5, 5, ".json") == 0) {
    parsed = cJSON_ParseWithLength(reinterpret_cast<const char *>(data), len);
    if (parsed == nullptr) return status_error(400, "Invalid JSON file", status);
  } else {
    return status_error(400, "File must be .zip or .json", status);
  }
  if (!cJSON_IsObject(parsed)) {
    cJSON_Delete(parsed);
    return status_error(422, "Invalid request", status);
  }
  ProjectRow p;
  std::vector<ImportBom> bom;
  std::vector<std::string> folders;
  import_parse_lenient(parsed, &p, &bom, &folders);
  cJSON_Delete(parsed);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr);
  return import_commit_locked(db, p, bom, folders, zip_files, actor, status);
}
