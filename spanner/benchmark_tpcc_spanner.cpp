#include <glog/logging.h>
#include <google/cloud/spanner/mutations.h>
#include <google/spanner/v1/spanner.grpc.pb.h>
#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

const int ITEMS_COUNT = 100000;
const int DISTRICTS_PER_WAREHOUSE = 10;
const int CUSTOMERS_PER_DISTRICT = 3000;

struct BenchParams {
  int num_threads = 4;
  int seconds = 60;
  int total_warehouses = 10;
  std::vector<int> local_warehouses;
  int num_partitions = 1;
  int num_regions = 1;
  int client_region = 0;
  std::string params_str;
  int seed = 1;

  double mix[5] = {45.0, 43.0, 4.0, 4.0, 4.0};
  double rem_item_prob = 0.01;
  double rem_payment_prob = 0.01;
};

struct Stats {
  std::vector<double> latencies[5];
  long committed = 0;
  long aborted = 0;
  long total_restarts = 0;
  long multi_home = 0;
  long multi_partition = 0;
  long single_partition = 0;
};

std::mutex log_mutex;
std::ofstream txn_log;

int NURand(std::mt19937& gen, int A, int x, int y) {
  std::uniform_int_distribution<int> rand1(0, A);
  std::uniform_int_distribution<int> rand2(x, y);
  int C = rand1(gen);
  return (((rand1(gen) | rand2(gen)) + C) % (y - x + 1)) + x;
}

std::string make_c_last(int num) {
  std::string syllables[] = {"BAR", "OUGHT", "ABLE", "PRI", "PRES", "ESE", "ANTI", "CALLY", "ATION", "EING"};
  return syllables[(num / 100) % 10] + syllables[(num / 10) % 10] + syllables[num % 10];
}

// ----------------------------------------------------------------------------
// RawSpannerTxn
// ----------------------------------------------------------------------------
class RawSpannerTxn {
public:
  std::shared_ptr<google::spanner::v1::Spanner::Stub> stub_;
  std::string session_name_;
  std::string txn_id_;

  RawSpannerTxn(std::shared_ptr<google::spanner::v1::Spanner::Stub> stub, std::string session_name)
      : stub_(stub), session_name_(session_name) {}

  bool Begin() {
    google::spanner::v1::BeginTransactionRequest req;
    req.set_session(session_name_);
    req.mutable_options()->mutable_read_write();
    google::spanner::v1::Transaction txn;
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
    auto status = stub_->BeginTransaction(&ctx, req, &txn);
    if (!status.ok()) {
        LOG(WARNING) << "BeginTransaction Error: " << status.error_message();
        return false;
    }
    txn_id_ = txn.id();
    return true;
  }

  std::vector<std::vector<google::protobuf::Value>> Read(
      const std::string& table,
      const std::vector<std::string>& columns,
      const google::spanner::v1::KeySet& keyset) {
      
      google::spanner::v1::ReadRequest req;
      req.set_session(session_name_);
      req.mutable_transaction()->set_id(txn_id_);
      req.set_table(table);
      for (const auto& col : columns) req.add_columns(col);
      *req.mutable_key_set() = keyset;

      grpc::ClientContext read_ctx;
      read_ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
      google::spanner::v1::ResultSet rs;
      auto status = stub_->Read(&read_ctx, req, &rs);
      
      std::vector<std::vector<google::protobuf::Value>> rows;
      if (!status.ok()) {
          LOG(WARNING) << "Read Error (" << table << "): " << status.error_message();
          return rows;
      }

      for (const auto& row : rs.rows()) {
          std::vector<google::protobuf::Value> current_row;
          for (const auto& val : row.values()) {
              current_row.push_back(val);
          }
          rows.push_back(current_row);
      }
      return rows;
  }

  std::vector<std::vector<google::protobuf::Value>> ExecuteQuery(
      const std::string& sql,
      const std::map<std::string, google::protobuf::Value>& params) {
      
      google::spanner::v1::ExecuteSqlRequest req;
      req.set_session(session_name_);
      req.mutable_transaction()->set_id(txn_id_);
      req.set_sql(sql);
      auto* param_map = req.mutable_params()->mutable_fields();
      for (const auto& kv : params) {
          (*param_map)[kv.first] = kv.second;
      }

      grpc::ClientContext read_ctx;
      read_ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
      google::spanner::v1::ResultSet rs;
      auto status = stub_->ExecuteSql(&read_ctx, req, &rs);
      
      std::vector<std::vector<google::protobuf::Value>> rows;
      if (!status.ok()) {
          LOG(WARNING) << "ExecuteQuery Error: " << status.error_message();
          return rows;
      }

      for (const auto& row : rs.rows()) {
          std::vector<google::protobuf::Value> current_row;
          for (const auto& val : row.values()) {
              current_row.push_back(val);
          }
          rows.push_back(current_row);
      }
      return rows;
  }

  google::cloud::Status Commit(const std::vector<google::spanner::v1::Mutation>& mutations) {
      google::spanner::v1::CommitRequest req;
      req.set_session(session_name_);
      req.set_transaction_id(txn_id_);
      for (const auto& m : mutations) {
          *req.add_mutations() = m;
      }
      google::spanner::v1::CommitResponse resp;
      grpc::ClientContext commit_ctx;
      commit_ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
      auto status = stub_->Commit(&commit_ctx, req, &resp);
      if (!status.ok()) {
          return google::cloud::Status(google::cloud::StatusCode::kAborted, status.error_message());
      }
      return google::cloud::Status();
  }
};

// Helpers for KeySets
google::spanner::v1::KeySet MakeSingleKey(const std::vector<google::protobuf::Value>& vals) {
    google::spanner::v1::KeySet ks;
    auto* key = ks.add_keys();
    for (const auto& v : vals) {
        *key->add_values() = v;
    }
    return ks;
}

void AddKeyToSet(google::spanner::v1::KeySet& ks, const std::vector<google::protobuf::Value>& vals) {
    auto* key = ks.add_keys();
    for (const auto& v : vals) {
        *key->add_values() = v;
    }
}

google::protobuf::Value IntVal(int64_t v) {
    google::protobuf::Value val;
    val.set_string_value(std::to_string(v)); // Spanner Int64 is string encoded in JSON/Proto
    return val;
}

google::protobuf::Value StringVal(const std::string& v) {
    google::protobuf::Value val;
    val.set_string_value(v);
    return val;
}

google::protobuf::Value DoubleVal(double v) {
    google::protobuf::Value val;
    val.set_number_value(v);
    return val;
}

// Extract string value as int64
int64_t AsInt(const google::protobuf::Value& v) {
    if (v.has_string_value()) return std::stoll(v.string_value());
    if (v.has_number_value()) return static_cast<int64_t>(v.number_value());
    return 0;
}

double AsDouble(const google::protobuf::Value& v) {
    if (v.has_number_value()) return v.number_value();
    if (v.has_string_value()) return std::stod(v.string_value());
    return 0.0;
}

bool RunNewOrder(std::shared_ptr<google::spanner::v1::Spanner::Stub> stub, std::string session_name, BenchParams& p, std::mt19937& gen, Stats& stats) {
  std::uniform_int_distribution<int> d_w_id_dist(0, p.local_warehouses.size() - 1);
  std::uniform_int_distribution<int> d_d_id_dist(1, DISTRICTS_PER_WAREHOUSE);
  std::uniform_int_distribution<int> d_c_id_dist(1, CUSTOMERS_PER_DISTRICT);
  std::uniform_int_distribution<int> ol_cnt_dist(5, 15);
  std::uniform_int_distribution<int> item_dist(1, ITEMS_COUNT);
  std::uniform_real_distribution<double> coin(0.0, 1.0);

  int w_id = p.local_warehouses[d_w_id_dist(gen)];
  int d_id = d_d_id_dist(gen);
  int c_id = NURand(gen, 1023, 1, CUSTOMERS_PER_DISTRICT);
  int ol_cnt = ol_cnt_dist(gen);

  std::vector<int> item_ids, supply_w_ids, quantities;
  bool all_local = true;

  bool is_multi_home = false;
  bool is_multi_partition = false;

  int w_region = (w_id - 1) % p.num_regions;

  for (int i = 0; i < ol_cnt; i++) {
    item_ids.push_back(NURand(gen, 8191, 1, ITEMS_COUNT));
    quantities.push_back(std::uniform_int_distribution<int>(1, 10)(gen));

    int supply_w_id = w_id;
    if (p.total_warehouses > 1 && coin(gen) < p.rem_item_prob) {
      do {
        supply_w_id = std::uniform_int_distribution<int>(1, p.total_warehouses)(gen);
      } while (supply_w_id == w_id);
      all_local = false;

      int sup_region = (supply_w_id - 1) % p.num_regions;
      if (sup_region != w_region)
        is_multi_home = true;
      else
        is_multi_partition = true;
    }
    supply_w_ids.push_back(supply_w_id);
  }

  int restarts = 0;
  
  while (true) {
      restarts++;
      RawSpannerTxn txn(stub, session_name);
      if (!txn.Begin()) {
          LOG(WARNING) << "NewOrder Error: Begin failed";
          return false;
      }

      std::vector<google::spanner::v1::Mutation> mutations;

      // 1. Read Warehouse tax
      auto w_row = txn.Read("warehouse", {"w_tax"}, MakeSingleKey({IntVal(w_id)}));
      if (w_row.empty()) continue; // retry or abort

      // 2. Read District tax, next_o_id
      int64_t d_next_o_id = -1;
      auto d_row = txn.Read("district", {"d_tax", "d_next_o_id"}, MakeSingleKey({IntVal(w_id), IntVal(d_id)}));
      if (d_row.empty()) continue;
      d_next_o_id = AsInt(d_row[0][1]);

      // Update District
      {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_update();
          write->set_table("district");
          write->add_columns("d_w_id"); write->add_columns("d_id"); write->add_columns("d_next_o_id");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(w_id);
          *vals->add_values() = IntVal(d_id);
          *vals->add_values() = IntVal(d_next_o_id + 1);
          mutations.push_back(m);
      }

      // 3. Read Customer
      auto c_row = txn.Read("customer", {"c_discount", "c_last", "c_credit"}, MakeSingleKey({IntVal(w_id), IntVal(d_id), IntVal(c_id)}));
      if (c_row.empty()) continue;

      // Insert Order
      {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_insert();
          write->set_table("orders");
          write->add_columns("o_w_id"); write->add_columns("o_d_id"); write->add_columns("o_id"); 
          write->add_columns("o_c_id"); write->add_columns("o_entry_d"); write->add_columns("o_carrier_id");
          write->add_columns("o_ol_cnt"); write->add_columns("o_all_local");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(w_id); *vals->add_values() = IntVal(d_id); *vals->add_values() = IntVal(d_next_o_id);
          *vals->add_values() = IntVal(c_id); 
          vals->add_values()->set_string_value("spanner.commit_timestamp()"); // PENDING
          vals->add_values()->set_null_value(google::protobuf::NULL_VALUE);
          *vals->add_values() = IntVal(ol_cnt); *vals->add_values() = IntVal(all_local ? 1 : 0);
          mutations.push_back(m);
      }

      {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_insert();
          write->set_table("new_order");
          write->add_columns("no_w_id"); write->add_columns("no_d_id"); write->add_columns("no_o_id");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(w_id); *vals->add_values() = IntVal(d_id); *vals->add_values() = IntVal(d_next_o_id);
          mutations.push_back(m);
      }

      bool item_not_found = false;
      
      google::spanner::v1::KeySet item_keys;
      google::spanner::v1::KeySet stock_keys;
      for (int i = 0; i < ol_cnt; i++) {
        AddKeyToSet(item_keys, {IntVal(item_ids[i])});
        AddKeyToSet(stock_keys, {IntVal(supply_w_ids[i]), IntVal(item_ids[i])});
      }

      auto i_rows = txn.Read("item", {"i_id", "i_price", "i_name", "i_data"}, item_keys);
      auto s_rows = txn.Read("stock", {"s_i_id", "s_w_id", "s_quantity", "s_ytd", "s_order_cnt", "s_remote_cnt"}, stock_keys);

      std::map<int64_t, std::vector<google::protobuf::Value>> item_map;
      for (const auto& r : i_rows) item_map[AsInt(r[0])] = r;

      std::map<std::pair<int64_t, int64_t>, std::vector<google::protobuf::Value>> stock_map;
      for (const auto& r : s_rows) stock_map[{AsInt(r[1]), AsInt(r[0])}] = r;

      // Items & Stock
      for (int i = 0; i < ol_cnt; i++) {
        int i_id = item_ids[i];
        int s_w_id = supply_w_ids[i];

        if (item_map.find(i_id) == item_map.end() || stock_map.find({s_w_id, i_id}) == stock_map.end()) {
          item_not_found = true;
          break;
        }

        auto& i_row = item_map[i_id];
        auto& s_row = stock_map[{s_w_id, i_id}];

        int64_t s_qty = AsInt(s_row[2]);
        int64_t s_ytd = AsInt(s_row[3]);
        int64_t s_order_cnt = AsInt(s_row[4]);
        int64_t s_remote_cnt = AsInt(s_row[5]);

        if (s_qty - quantities[i] >= 10)
          s_qty -= quantities[i];
        else
          s_qty = s_qty - quantities[i] + 91;

        {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_update();
          write->set_table("stock");
          write->add_columns("s_w_id"); write->add_columns("s_i_id"); write->add_columns("s_quantity");
          write->add_columns("s_ytd"); write->add_columns("s_order_cnt"); write->add_columns("s_remote_cnt");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(s_w_id); *vals->add_values() = IntVal(i_id); *vals->add_values() = IntVal(s_qty);
          *vals->add_values() = IntVal(s_ytd + quantities[i]); *vals->add_values() = IntVal(s_order_cnt + 1);
          *vals->add_values() = IntVal(s_remote_cnt + (s_w_id == w_id ? 0 : 1));
          mutations.push_back(m);
        }

        {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_insert();
          write->set_table("order_line");
          write->add_columns("ol_w_id"); write->add_columns("ol_d_id"); write->add_columns("ol_o_id");
          write->add_columns("ol_number"); write->add_columns("ol_i_id"); write->add_columns("ol_supply_w_id");
          write->add_columns("ol_delivery_d"); write->add_columns("ol_quantity"); write->add_columns("ol_amount");
          write->add_columns("ol_dist_info");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(w_id); *vals->add_values() = IntVal(d_id); *vals->add_values() = IntVal(d_next_o_id);
          *vals->add_values() = IntVal(i + 1); *vals->add_values() = IntVal(i_id); *vals->add_values() = IntVal(s_w_id);
          vals->add_values()->set_null_value(google::protobuf::NULL_VALUE);
          double amount = quantities[i] * AsDouble(i_row[1]);
          *vals->add_values() = IntVal(quantities[i]); *vals->add_values() = DoubleVal(amount); *vals->add_values() = StringVal("dist_info");
          mutations.push_back(m);
        }
      }

      if (item_not_found) continue;

      auto commit_result = txn.Commit(mutations);
      if (commit_result.ok()) {
          if (is_multi_home) stats.multi_home++;
          else if (is_multi_partition) stats.multi_partition++;
          else stats.single_partition++;
          stats.total_restarts += (restarts - 1);
          return true;
      }
      if (commit_result.code() == google::cloud::StatusCode::kAborted) continue;
      LOG(WARNING) << "NewOrder Error: " << commit_result.message();
      return false;
  }
}

bool RunPayment(std::shared_ptr<google::spanner::v1::Spanner::Stub> stub, std::string session_name, BenchParams& p, std::mt19937& gen, Stats& stats) {
  std::uniform_int_distribution<int> d_w_id_dist(0, p.local_warehouses.size() - 1);
  std::uniform_int_distribution<int> d_d_id_dist(1, DISTRICTS_PER_WAREHOUSE);
  std::uniform_real_distribution<double> coin(0.0, 1.0);

  int w_id = p.local_warehouses[d_w_id_dist(gen)];
  int d_id = d_d_id_dist(gen);
  int c_w_id = w_id;
  int c_d_id = d_id;

  bool is_multi_home = false;
  bool is_multi_partition = false;
  int w_region = (w_id - 1) % p.num_regions;

  if (p.total_warehouses > 1 && coin(gen) < p.rem_payment_prob) {
    do {
      c_w_id = std::uniform_int_distribution<int>(1, p.total_warehouses)(gen);
    } while (c_w_id == w_id);
    c_d_id = d_d_id_dist(gen);

    int c_region = (c_w_id - 1) % p.num_regions;
    if (w_region != c_region)
      is_multi_home = true;
    else
      is_multi_partition = true;
  }

  double h_amount = std::uniform_real_distribution<double>(1.00, 5000.00)(gen);
  bool by_name = coin(gen) <= 0.60;
  int c_id = -1;
  std::string c_last;
  if (by_name) {
    c_last = make_c_last(NURand(gen, 255, 0, 999));
  } else {
    c_id = NURand(gen, 1023, 1, CUSTOMERS_PER_DISTRICT);
  }

  int restarts = 0;
  
  while (true) {
      restarts++;
      RawSpannerTxn txn(stub, session_name);
      if (!txn.Begin()) return false;
      std::vector<google::spanner::v1::Mutation> mutations;

      // Read/Update Warehouse
      auto w_row = txn.Read("warehouse", {"w_ytd"}, MakeSingleKey({IntVal(w_id)}));
      if (w_row.empty()) continue;
      double w_ytd = AsDouble(w_row[0][0]);
      
      {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_update();
          write->set_table("warehouse");
          write->add_columns("w_id"); write->add_columns("w_ytd");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(w_id); *vals->add_values() = DoubleVal(w_ytd + h_amount);
          mutations.push_back(m);
      }

      // Read/Update District
      auto d_row = txn.Read("district", {"d_ytd"}, MakeSingleKey({IntVal(w_id), IntVal(d_id)}));
      if (d_row.empty()) continue;
      double d_ytd = AsDouble(d_row[0][0]);

      {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_update();
          write->set_table("district");
          write->add_columns("d_w_id"); write->add_columns("d_id"); write->add_columns("d_ytd");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(w_id); *vals->add_values() = IntVal(d_id); *vals->add_values() = DoubleVal(d_ytd + h_amount);
          mutations.push_back(m);
      }

      double c_balance = 0.0, c_ytd_payment = 0.0;
      int64_t c_payment_cnt = 0;
      int64_t target_c_id = c_id;

      if (by_name) {
          std::map<std::string, google::protobuf::Value> params = {
              {"w", IntVal(c_w_id)}, {"d", IntVal(c_d_id)}, {"last", StringVal(c_last)}
          };
          auto c_res = txn.ExecuteQuery("SELECT c_id, c_balance, c_ytd_payment, c_payment_cnt FROM customer "
                                        "WHERE c_w_id = @w AND c_d_id = @d AND c_last = @last ORDER BY c_first ASC", params);
          if (c_res.empty()) return false;
          target_c_id = AsInt(c_res[c_res.size() / 2][0]);
      }

      auto c_row = txn.Read("customer", {"c_balance", "c_ytd_payment", "c_payment_cnt"}, MakeSingleKey({IntVal(c_w_id), IntVal(c_d_id), IntVal(target_c_id)}));
      if (c_row.empty()) continue;
      c_balance = AsDouble(c_row[0][0]);
      c_ytd_payment = AsDouble(c_row[0][1]);
      c_payment_cnt = AsInt(c_row[0][2]);

      {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_update();
          write->set_table("customer");
          write->add_columns("c_w_id"); write->add_columns("c_d_id"); write->add_columns("c_id");
          write->add_columns("c_balance"); write->add_columns("c_ytd_payment"); write->add_columns("c_payment_cnt");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(c_w_id); *vals->add_values() = IntVal(c_d_id); *vals->add_values() = IntVal(target_c_id);
          *vals->add_values() = DoubleVal(c_balance - h_amount); *vals->add_values() = DoubleVal(c_ytd_payment + h_amount);
          *vals->add_values() = IntVal(c_payment_cnt + 1);
          mutations.push_back(m);
      }

      {
          google::spanner::v1::Mutation m;
          auto* write = m.mutable_insert();
          write->set_table("history");
          write->add_columns("h_uuid"); write->add_columns("h_c_id"); write->add_columns("h_c_d_id");
          write->add_columns("h_c_w_id"); write->add_columns("h_d_id"); write->add_columns("h_w_id");
          write->add_columns("h_date"); write->add_columns("h_amount"); write->add_columns("h_data");
          auto* vals = write->add_values();
          *vals->add_values() = StringVal("h_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
          *vals->add_values() = IntVal(target_c_id); *vals->add_values() = IntVal(c_d_id); *vals->add_values() = IntVal(c_w_id);
          *vals->add_values() = IntVal(d_id); *vals->add_values() = IntVal(w_id);
          vals->add_values()->set_string_value("spanner.commit_timestamp()");
          *vals->add_values() = DoubleVal(h_amount); *vals->add_values() = StringVal("hist");
          mutations.push_back(m);
      }

      auto commit_result = txn.Commit(mutations);
      if (commit_result.ok()) {
          if (is_multi_home) stats.multi_home++;
          else if (is_multi_partition) stats.multi_partition++;
          else stats.single_partition++;
          stats.total_restarts += (restarts - 1);
          return true;
      }
      if (commit_result.code() == google::cloud::StatusCode::kAborted) continue;
      LOG(WARNING) << "Payment Error: " << commit_result.message();
      return false;
  }
}

bool RunOrderStatus(std::shared_ptr<google::spanner::v1::Spanner::Stub> stub, std::string session_name, BenchParams& p, std::mt19937& gen, Stats& stats) {
  std::uniform_int_distribution<int> d_w_id_dist(0, p.local_warehouses.size() - 1);
  std::uniform_int_distribution<int> d_d_id_dist(1, DISTRICTS_PER_WAREHOUSE);
  std::uniform_real_distribution<double> coin(0.0, 1.0);

  int w_id = p.local_warehouses[d_w_id_dist(gen)];
  int d_id = d_d_id_dist(gen);

  bool by_name = coin(gen) <= 0.60;
  int c_id = -1;
  std::string c_last;
  if (by_name)
    c_last = make_c_last(NURand(gen, 255, 0, 999));
  else
    c_id = NURand(gen, 1023, 1, CUSTOMERS_PER_DISTRICT);

  int restarts = 0;
  
  while (true) {
      restarts++;
      RawSpannerTxn txn(stub, session_name);
      if (!txn.Begin()) return false;

      int64_t target_c_id = c_id;

      if (by_name) {
          std::map<std::string, google::protobuf::Value> params = {
              {"w", IntVal(w_id)}, {"d", IntVal(d_id)}, {"last", StringVal(c_last)}
          };
          auto c_res = txn.ExecuteQuery("SELECT c_id FROM customer WHERE c_w_id = @w AND c_d_id = @d AND c_last = @last ORDER BY c_first ASC", params);
          if (c_res.empty()) return false;
          target_c_id = AsInt(c_res[c_res.size() / 2][0]);
      }

      std::map<std::string, google::protobuf::Value> params = {
          {"w", IntVal(w_id)}, {"d", IntVal(d_id)}, {"c", IntVal(target_c_id)}
      };
      auto o_res = txn.ExecuteQuery("SELECT o_id FROM orders WHERE o_w_id = @w AND o_d_id = @d AND o_c_id = @c ORDER BY o_id DESC LIMIT 1", params);

      int64_t max_o_id = -1;
      if (!o_res.empty()) {
          max_o_id = AsInt(o_res[0][0]);
      }

      if (max_o_id != -1) {
          std::map<std::string, google::protobuf::Value> ol_params = {
              {"w", IntVal(w_id)}, {"d", IntVal(d_id)}, {"o", IntVal(max_o_id)}
          };
          auto ol_res = txn.ExecuteQuery("SELECT ol_i_id FROM order_line WHERE ol_w_id = @w AND ol_d_id = @d AND ol_o_id = @o", ol_params);
      }

      auto commit_result = txn.Commit({});
      if (commit_result.ok()) {
          stats.single_partition++;
          stats.total_restarts += (restarts - 1);
          return true;
      }
      if (commit_result.code() == google::cloud::StatusCode::kAborted) continue;
      LOG(WARNING) << "OrderStatus Error: " << commit_result.message();
      return false;
  }
}

bool RunDelivery(std::shared_ptr<google::spanner::v1::Spanner::Stub> stub, std::string session_name, BenchParams& p, std::mt19937& gen, Stats& stats) {
  std::uniform_int_distribution<int> d_w_id_dist(0, p.local_warehouses.size() - 1);
  int w_id = p.local_warehouses[d_w_id_dist(gen)];
  int carrier_id = std::uniform_int_distribution<int>(1, 10)(gen);

  int restarts = 0;
  while (true) {
      restarts++;
      RawSpannerTxn txn(stub, session_name);
      if (!txn.Begin()) return false;
      std::vector<google::spanner::v1::Mutation> mutations;

      // 1. Get min no_o_id for all districts
      std::map<std::string, google::protobuf::Value> params = {
          {"w", IntVal(w_id)}
      };
      auto min_o_res = txn.ExecuteQuery("SELECT no_d_id, MIN(no_o_id) FROM new_order WHERE no_w_id = @w GROUP BY no_d_id", params);

      if (min_o_res.empty()) {
          auto commit_result = txn.Commit({});
          if (commit_result.ok()) {
              stats.single_partition++;
              stats.total_restarts += (restarts - 1);
              return true;
          }
          if (commit_result.code() == google::cloud::StatusCode::kAborted) continue;
          return false;
      }

      std::vector<std::pair<int, int64_t>> district_orders;
      google::spanner::v1::KeySet order_keys;
      google::spanner::v1::KeySet ol_keys;

      for (const auto& row : min_o_res) {
          int d_id = AsInt(row[0]);
          int64_t min_o_id = AsInt(row[1]);
          district_orders.push_back({d_id, min_o_id});

          {
              google::spanner::v1::Mutation m;
              auto* write = m.mutable_delete_();
              write->set_table("new_order");
              *write->mutable_key_set() = MakeSingleKey({IntVal(w_id), IntVal(d_id), IntVal(min_o_id)});
              mutations.push_back(m);
          }
          
          {
              google::spanner::v1::Mutation m;
              auto* write = m.mutable_update();
              write->set_table("orders");
              write->add_columns("o_w_id"); write->add_columns("o_d_id"); write->add_columns("o_id"); write->add_columns("o_carrier_id");
              auto* vals = write->add_values();
              *vals->add_values() = IntVal(w_id); *vals->add_values() = IntVal(d_id); *vals->add_values() = IntVal(min_o_id); *vals->add_values() = IntVal(carrier_id);
              mutations.push_back(m);
          }

          AddKeyToSet(order_keys, {IntVal(w_id), IntVal(d_id), IntVal(min_o_id)});

          auto* range = ol_keys.add_ranges();
          auto* start = range->mutable_start_closed();
          *start->add_values() = IntVal(w_id); *start->add_values() = IntVal(d_id); *start->add_values() = IntVal(min_o_id); *start->add_values() = IntVal(1);
          auto* end = range->mutable_end_closed();
          *end->add_values() = IntVal(w_id); *end->add_values() = IntVal(d_id); *end->add_values() = IntVal(min_o_id); *end->add_values() = IntVal(15);
      }

      // 2. Read order_line
      auto ol_rows = txn.Read("order_line", {"ol_d_id", "ol_o_id", "ol_number", "ol_amount"}, ol_keys);
      std::map<std::pair<int, int64_t>, double> order_sums;

      for (const auto& row : ol_rows) {
          int d_id = AsInt(row[0]);
          int64_t o_id = AsInt(row[1]);
          int ol_number = AsInt(row[2]);
          double amount = AsDouble(row[3]);
          order_sums[{d_id, o_id}] += amount;

          google::spanner::v1::Mutation m;
          auto* write = m.mutable_update();
          write->set_table("order_line");
          write->add_columns("ol_w_id"); write->add_columns("ol_d_id"); write->add_columns("ol_o_id");
          write->add_columns("ol_number"); write->add_columns("ol_delivery_d");
          auto* vals = write->add_values();
          *vals->add_values() = IntVal(w_id); *vals->add_values() = IntVal(d_id); *vals->add_values() = IntVal(o_id);
          *vals->add_values() = IntVal(ol_number); vals->add_values()->set_string_value("spanner.commit_timestamp()");
          mutations.push_back(m);
      }

      // 3. Read orders for customer ID
      auto o_rows = txn.Read("orders", {"o_d_id", "o_id", "o_c_id"}, order_keys);
      google::spanner::v1::KeySet customer_keys;
      std::map<std::pair<int, int64_t>, int64_t> order_to_customer;

      for (const auto& row : o_rows) {
          int d_id = AsInt(row[0]);
          int64_t o_id = AsInt(row[1]);
          int64_t c_id = AsInt(row[2]);
          order_to_customer[{d_id, o_id}] = c_id;
          AddKeyToSet(customer_keys, {IntVal(w_id), IntVal(d_id), IntVal(c_id)});
      }

      // 4. Read customers for balance
      if (customer_keys.keys_size() > 0) {
          auto c_rows = txn.Read("customer", {"c_d_id", "c_id", "c_balance", "c_delivery_cnt"}, customer_keys);
          std::map<std::pair<int, int64_t>, std::pair<double, int64_t>> customer_data;
          
          for (const auto& row : c_rows) {
              int d_id = AsInt(row[0]);
              int64_t c_id = AsInt(row[1]);
              double balance = AsDouble(row[2]);
              int64_t del_cnt = AsInt(row[3]);
              customer_data[{d_id, c_id}] = {balance, del_cnt};
          }

          for (const auto& do_pair : district_orders) {
              int d_id = do_pair.first;
              int64_t o_id = do_pair.second;
              
              if (order_to_customer.count({d_id, o_id})) {
                  int64_t c_id = order_to_customer[{d_id, o_id}];
                  if (customer_data.count({d_id, c_id})) {
                      double sum_amount = order_sums[{d_id, o_id}];
                      double c_balance = customer_data[{d_id, c_id}].first;
                      int64_t c_del_cnt = customer_data[{d_id, c_id}].second;

                      google::spanner::v1::Mutation m;
                      auto* write = m.mutable_update();
                      write->set_table("customer");
                      write->add_columns("c_w_id"); write->add_columns("c_d_id"); write->add_columns("c_id");
                      write->add_columns("c_balance"); write->add_columns("c_delivery_cnt");
                      auto* vals = write->add_values();
                      *vals->add_values() = IntVal(w_id); *vals->add_values() = IntVal(d_id); *vals->add_values() = IntVal(c_id);
                      *vals->add_values() = DoubleVal(c_balance + sum_amount); *vals->add_values() = IntVal(c_del_cnt + 1);
                      mutations.push_back(m);
                  }
              }
          }
      }

      auto commit_result = txn.Commit(mutations);
      if (commit_result.ok()) {
          stats.single_partition++;
          stats.total_restarts += (restarts - 1);
          return true;
      }
      if (commit_result.code() == google::cloud::StatusCode::kAborted) continue;
      LOG(WARNING) << "Delivery Error: " << commit_result.message();
      return false;
  }
}

bool RunStockLevel(std::shared_ptr<google::spanner::v1::Spanner::Stub> stub, std::string session_name, BenchParams& p, std::mt19937& gen, Stats& stats) {
  std::uniform_int_distribution<int> d_w_id_dist(0, p.local_warehouses.size() - 1);
  std::uniform_int_distribution<int> d_d_id_dist(1, DISTRICTS_PER_WAREHOUSE);

  int w_id = p.local_warehouses[d_w_id_dist(gen)];
  int d_id = d_d_id_dist(gen);
  int threshold = std::uniform_int_distribution<int>(10, 20)(gen);

  int restarts = 0;
  while (true) {
      restarts++;
      RawSpannerTxn txn(stub, session_name);
      if (!txn.Begin()) return false;

      auto d_res = txn.Read("district", {"d_next_o_id"}, MakeSingleKey({IntVal(w_id), IntVal(d_id)}));
      if (d_res.empty()) continue;
      int64_t d_next_o_id = AsInt(d_res[0][0]);

      std::map<std::string, google::protobuf::Value> params = {
          {"w", IntVal(w_id)}, {"d", IntVal(d_id)}, {"o1", IntVal(d_next_o_id - 20)}, {"o2", IntVal(d_next_o_id)}
      };
      auto ol_res = txn.ExecuteQuery("SELECT DISTINCT ol_i_id FROM order_line WHERE ol_w_id = @w AND ol_d_id = @d AND ol_o_id >= @o1 AND ol_o_id < @o2", params);

      int count = 0;
      google::spanner::v1::KeySet stock_keys;
      for (const auto& row : ol_res) {
          int64_t i_id = AsInt(row[0]);
          AddKeyToSet(stock_keys, {IntVal(w_id), IntVal(i_id)});
      }

      if (stock_keys.keys_size() > 0) {
          auto s_res = txn.Read("stock", {"s_quantity"}, stock_keys);
          for (const auto& s_row : s_res) {
              if (AsInt(s_row[0]) < threshold) count++;
          }
      }

      auto commit_result = txn.Commit({});
      if (commit_result.ok()) {
          stats.single_partition++;
          stats.total_restarts += (restarts - 1);
          return true;
      }
      if (commit_result.code() == google::cloud::StatusCode::kAborted) continue;
      LOG(WARNING) << "StockLevel Error: " << commit_result.message();
      return false;
  }
}

void parse_params(BenchParams& p) {
  if (p.params_str.empty()) return;
  std::stringstream ss(p.params_str);
  std::string item;
  while (std::getline(ss, item, ',')) {
    size_t eq_pos = item.find('=');
    if (eq_pos != std::string::npos) {
      std::string k = item.substr(0, eq_pos);
      std::string v = item.substr(eq_pos + 1);
      if (k == "rem_item_prob")
        p.rem_item_prob = std::stod(v);
      else if (k == "rem_payment_prob")
        p.rem_payment_prob = std::stod(v);
      else if (k == "mh" || k == "mp") {
      }
    }
  }
}

void worker(int thread_id, std::shared_ptr<google::spanner::v1::Spanner::Stub> stub, std::string session_name,
            BenchParams p, std::atomic<bool>& running, Stats& stats) {

  std::mt19937 gen(p.seed + thread_id);
  std::uniform_real_distribution<double> txn_dist(0.0, 100.0);

  auto t_start = std::chrono::high_resolution_clock::now();
  int txn_count = 0;

  while (running.load()) {
    double r = txn_dist(gen);
    int type = 0;

    auto start = std::chrono::high_resolution_clock::now();
    bool success = false;

    if (r < p.mix[0]) {
      type = 0;
      success = RunNewOrder(stub, session_name, p, gen, stats);
    } else if (r < p.mix[0] + p.mix[1]) {
      type = 1;
      success = RunPayment(stub, session_name, p, gen, stats);
    } else if (r < p.mix[0] + p.mix[1] + p.mix[2]) {
      type = 2;
      success = RunOrderStatus(stub, session_name, p, gen, stats);
    } else if (r < p.mix[0] + p.mix[1] + p.mix[2] + p.mix[3]) {
      type = 3;
      success = RunDelivery(stub, session_name, p, gen, stats);
    } else {
      type = 4;
      success = RunStockLevel(stub, session_name, p, gen, stats);
    }

    auto end = std::chrono::high_resolution_clock::now();
    double lat_ms = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count() / 1000.0;

    if (success) {
      stats.committed++;
      stats.latencies[type].push_back(lat_ms);

      if (std::uniform_real_distribution<double>(0.0, 1.0)(gen) < 0.1) {
        const char* txn_code_names[] = {"new_order", "payment", "order_status", "delivery", "stock_level"};
        auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end.time_since_epoch()).count();
        auto sent_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
        std::lock_guard<std::mutex> lock(log_mutex);
        txn_log << txn_count++ << "," << thread_id << ",0,0," << txn_code_names[type] << ",0,0," << sent_ns << ","
                << now_ns << "," << txn_code_names[type] << "\n";
      }
    } else {
      stats.aborted++;
    }
  }
}

int main(int argc, char** argv) {
  google::InitGoogleLogging(argv[0]);

  if (argc < 4) {
    std::cerr << "Usage: " << argv[0]
              << " <ip> <threads> <duration> <total_warehouses> <active_warehouses> <nparts> <nregs> <client_region> "
                 "'<params>' <seed>\n";
    return 1;
  }

  std::string ip = argv[1];
  
  // Setup Raw GRPC
  auto channel = grpc::CreateChannel(ip + ":30000", grpc::InsecureChannelCredentials());
  std::shared_ptr<google::spanner::v1::Spanner::Stub> stub = google::spanner::v1::Spanner::NewStub(channel);

  google::spanner::v1::CreateSessionRequest creq;
  creq.set_database("projects/default/instances/default/databases/geo-bench");
  creq.mutable_session()->set_multiplexed(true);

  google::spanner::v1::Session session;
  grpc::ClientContext ctx;
  grpc::Status status = stub->CreateSession(&ctx, creq, &session);
  if (!status.ok()) {
    std::cerr << "Error creating multiplexed session: " << status.error_message() << "\n";
    return 1;
  }
  std::string session_name = session.name();

  BenchParams p;
  p.num_threads = std::stoi(argv[2]);
  p.seconds = std::stoi(argv[3]);
  int dummy_active_warehouses = 10;
  if (argc > 4) p.total_warehouses = std::stoi(argv[4]);
  if (argc > 5) dummy_active_warehouses = std::stoi(argv[5]);
  if (argc > 6) p.num_partitions = std::stoi(argv[6]);
  if (argc > 7) p.num_regions = std::stoi(argv[7]);
  if (argc > 8) p.client_region = std::stoi(argv[8]);
  if (argc > 9) p.params_str = argv[9];
  if (argc > 10) p.seed = std::stoi(argv[10]);

  // Populate local warehouses
  for (int i = 1; i <= p.total_warehouses; i++) {
    if (((i - 1) / p.num_partitions) % p.num_regions == p.client_region) {
      p.local_warehouses.push_back(i);
    }
  }

  // Fallback if the user configures too few warehouses for the number of regions/partitions
  if (p.local_warehouses.empty()) {
    std::cerr << "Warning: No local warehouses assigned to region " << p.client_region 
              << ". Falling back to warehouse 1 to prevent crash.\n";
    p.local_warehouses.push_back(1);
  }

  parse_params(p);

  LOG(INFO) << "Arguments:";
  LOG(INFO) << "Workload: tpcc";
  LOG(INFO) << "Params: " << p.params_str;
  LOG(INFO) << "Num threads: " << p.num_threads;
  LOG(INFO) << "Duration: " << p.seconds;
  LOG(INFO) << "Total warehouses: " << p.total_warehouses;
  LOG(INFO) << "Total warehouses: " << p.total_warehouses << ", Local warehouses for region " << p.client_region << ": " << p.local_warehouses.size();

  txn_log.open("transactions.csv");
  txn_log << "txn_id,coordinator,regions,partitions,generator,restarts,global_log_pos,sent_at,received_at,code\n";

  std::atomic<bool> running{true};
  std::vector<Stats> all_stats(p.num_threads);
  std::vector<std::thread> threads;

  LOG(INFO) << "Start sending transactions for TPC-C on Spanner";
  auto start_time = std::chrono::high_resolution_clock::now();

  for (int i = 0; i < p.num_threads; ++i) {
    threads.emplace_back(worker, i, stub, session_name, p, std::ref(running), std::ref(all_stats[i]));
  }

  std::this_thread::sleep_for(std::chrono::seconds(p.seconds));
  running = false;
  for (auto& t : threads) t.join();

  auto end_time = std::chrono::high_resolution_clock::now();
  auto total_elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end_time - start_time).count();

  long committed = 0, aborted = 0, restarts = 0, mp = 0, sp = 0, mh = 0;
  std::vector<double> combined_latencies[5];

  for (auto& s : all_stats) {
    committed += s.committed;
    aborted += s.aborted;
    restarts += s.total_restarts;
    mh += s.multi_home;
    mp += s.multi_partition;
    sp += s.single_partition;
    for (int i = 0; i < 5; i++) {
      combined_latencies[i].insert(combined_latencies[i].end(), s.latencies[i].begin(), s.latencies[i].end());
    }
  }

  for (int i = 0; i < 5; i++) {
    std::sort(combined_latencies[i].begin(), combined_latencies[i].end());
  }

  std::ofstream summary("summary.csv");
  summary << "committed,aborted,not_started,restarted,single_home,foreign_single_home,multi_home,single_partition,"
             "multi_partition,remaster,elapsed_time\n";
  summary << committed << "," << aborted << ",0," << restarts << "," << (committed - mh) << ",0," << mh << "," << sp
          << "," << mp << ",0," << total_elapsed_ns << "\n";
  summary.close();

  LOG(INFO) << std::fixed << std::setprecision(2);
  LOG(INFO) << "\n--- RESULTS ---";
  LOG(INFO) << "Avg. TPS: " << (double)committed / (total_elapsed_ns / 1000000000.0);
  
  const char* txn_names[] = {"NewOrder", "Payment", "OrderStatus", "Delivery", "StockLevel"};
  for (int i = 0; i < 5; i++) {
    LOG(INFO) << txn_names[i] << " TPS: " << (double)combined_latencies[i].size() / (total_elapsed_ns / 1000000000.0);
  }

  std::vector<double> overall_latencies;
  for (int i = 0; i < 5; i++) {
    overall_latencies.insert(overall_latencies.end(), combined_latencies[i].begin(), combined_latencies[i].end());
  }
  std::sort(overall_latencies.begin(), overall_latencies.end());

  if (!overall_latencies.empty()) {
    LOG(INFO) << "Overall P50 Latency: " << overall_latencies[overall_latencies.size() * 0.50] << " ms";
    LOG(INFO) << "Overall P95 Latency: " << overall_latencies[overall_latencies.size() * 0.95] << " ms";
    LOG(INFO) << "Overall P99 Latency: " << overall_latencies[overall_latencies.size() * 0.99] << " ms";
  }

  for (int i = 0; i < 5; i++) {
    if (!combined_latencies[i].empty()) {
      LOG(INFO) << txn_names[i] << " P50 Latency: " << combined_latencies[i][combined_latencies[i].size() * 0.50] << " ms";
      LOG(INFO) << txn_names[i] << " P95 Latency: " << combined_latencies[i][combined_latencies[i].size() * 0.95] << " ms";
      LOG(INFO) << txn_names[i] << " P99 Latency: " << combined_latencies[i][combined_latencies[i].size() * 0.99] << " ms";
    }
  }

  return 0;
}
