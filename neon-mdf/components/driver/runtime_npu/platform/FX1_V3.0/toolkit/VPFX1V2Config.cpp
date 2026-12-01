#include "device/VP_FX1_V2.0/toolkit/VPFX1V2Config.h"
#include "device/VP_FX1_V2.0/VPFX1V2NPUTarget.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"

#include <algorithm>
#include <functional>
#include <map>
#include <vector>

namespace vp_fx1_v2 {
namespace {

bool readJSON(const std::string &path, llvm::json::Value &out, std::string &err) {
  auto buf = llvm::MemoryBuffer::getFile(path);
  if (!buf) {
    err = "cannot read " + path + ": " + buf.getError().message();
    return false;
  }
  auto parsed = llvm::json::parse((*buf)->getBuffer());
  if (!parsed) {
    err = path + ": " + llvm::toString(parsed.takeError());
    return false;
  }
  out = std::move(*parsed);
  return true;
}

/// Python str() of a JSON scalar, as lowering.py formats it into option strings.
bool scalarToString(const llvm::json::Value &v, std::string &out) {
  if (auto s = v.getAsString()) { out = s->str(); return true; }
  if (auto i = v.getAsInteger()) { out = std::to_string(*i); return true; }
  return false;
}

int64_t getInt(const llvm::json::Object *o, llvm::StringRef key, int64_t dflt) {
  if (o)
    if (auto v = o->getInteger(key))
      return *v;
  return dflt;
}

std::vector<std::string> stringList(const llvm::json::Object &o, llvm::StringRef key) {
  std::vector<std::string> out;
  if (const auto *a = o.getArray(key))
    for (const auto &e : *a)
      if (auto s = e.getAsString())
        out.push_back(s->str());
  return out;
}

/// Keys in sorted order. Every consumer below is order-insensitive (attach-hw-map
/// builds a DictionaryAttr; opcode ids are sorted numerically), so this only
/// makes the strings deterministic.
std::vector<std::string> sortedKeys(const llvm::json::Object &o) {
  std::vector<std::string> keys;
  for (const auto &kv : o)
    keys.push_back(kv.first.str());
  std::sort(keys.begin(), keys.end());
  return keys;
}

} // namespace

bool HWConfig::load(const std::string &dir, bool strict, HWConfig &hw, std::string &err) {
  llvm::json::Value accV(nullptr), cpuV(nullptr), mapV(nullptr);
  if (!readJSON(dir + "/FX1_acc.json", accV, err) ||
      !readJSON(dir + "/FX1_cpu.json", cpuV, err) ||
      !readJSON(dir + "/FX1_hw_map.json", mapV, err))
    return false;
  const llvm::json::Object *acc = accV.getAsObject();
  const llvm::json::Object *cpu = cpuV.getAsObject();
  const llvm::json::Object *map = mapV.getAsObject();
  if (!acc || !cpu || !map) {
    err = dir + ": every hw_config JSON file must contain an object";
    return false;
  }

  // ---- lowering.py: HWConfig properties ----
  const llvm::json::Object *layout = acc->getObject("memory_layout");
  auto buffer = [&](llvm::StringRef name) -> const llvm::json::Object * {
    return layout ? layout->getObject(name) : nullptr;
  };
  hw.tile_size = getInt(acc, "tile_size", 32);
  hw.a_buffer_size = getInt(buffer("#A_Buffer"), "size", 32768);
  hw.b_buffer_size = getInt(buffer("#B_Buffer"), "size", 32768);
  hw.c_buffer_size = getInt(buffer("#C_Buffer"), "size", 196608);
  hw.a_bank_size = getInt(buffer("#A_Buffer"), "bank_size",
                          getInt(buffer("#A_Buffer"), "size", 161792) / 2);
  hw.b_bank_size = getInt(buffer("#B_Buffer"), "bank_size",
                          getInt(buffer("#B_Buffer"), "size", 165888) / 2);
  hw.number_of_caches = getInt(cpu, "NPU_memory_tiers", 1);
  hw.element_size = getInt(acc, "data_size", 1);

  // ---- lowering.py: HWConfig.build_hw_map_str() ----
  {
    std::string s = "npu_base=";
    std::string base = "0x48102000";
    if (const auto *nb = map->getObject("npu_base"))
      if (const auto *a = nb->get("address"))
        scalarToString(*a, base);
    s += base + ";";
    if (const auto *regions = map->getObject("sram_regions")) {
      for (const std::string &region : sortedKeys(*regions)) {
        std::string off = "None", depth = "None"; // Python formats a missing key as None
        if (const auto *cfg = regions->getObject(region)) {
          if (const auto *v = cfg->get("offset")) scalarToString(*v, off);
          if (const auto *v = cfg->get("depth")) scalarToString(*v, depth);
        }
        std::string r = llvm::StringRef(region).lower();
        s += "sram_" + r + "_offset=" + off + ";sram_" + r + "_depth=" + depth + ";";
      }
    }
    if (const auto *regs = map->getObject("register_map")) {
      std::vector<std::string> kv;
      for (const std::string &key : sortedKeys(*regs)) {
        std::string v;
        if (!scalarToString(*regs->get(key), v)) {
          err = dir + "/FX1_hw_map.json: register_map." + key + " must be a string or integer";
          return false;
        }
        kv.push_back(key + "=" + v);
      }
      s += llvm::join(kv, ";");
    }
    hw.hw_map_params = s;
  }

  // ---- lowering.py: PassOptionsBuilder.build() ----
  const llvm::json::Array *dma = acc->getArray("dma_config");
  if (!dma || dma->size() < 5) {
    err = dir + "/FX1_acc.json: dma_config must list 5 values";
    return false;
  }
  for (size_t i = 0; i < 5; ++i)
    if (!scalarToString((*dma)[i], hw.dma[i])) {
      err = dir + "/FX1_acc.json: dma_config entries must be strings or integers";
      return false;
    }

  // ISA.opcodes: {"<id>": [{"READ": {"data": "A"}}, ...]} -> op_map[id] = "sA_sB"
  std::map<int64_t, std::string> opMap; // ascending id == file order of the shipped configs
  if (const auto *isa = acc->getObject("ISA"))
    if (const auto *ops = isa->getObject("opcodes"))
      for (const auto &entry : *ops) {
        int64_t id;
        if (llvm::StringRef(entry.first).getAsInteger(10, id)) {
          err = dir + "/FX1_acc.json: ISA.opcodes key '" + entry.first.str() + "' is not an integer";
          return false;
        }
        std::vector<std::string> parts;
        if (const auto *cmds = entry.second.getAsArray())
          for (const auto &cmd : *cmds)
            if (const auto *c = cmd.getAsObject())
              for (const auto &verb : *c) { // one verb per command object in every shipped config
                llvm::StringRef v = verb.first;
                const char *prefix = v == "READ" ? "s" : v == "COMPUTE" ? "c"
                                   : (v == "SEND" || v == "WRITE") ? "r" : nullptr;
                if (!prefix)
                  continue;
                std::string data;
                if (const auto *params = verb.second.getAsObject())
                  if (auto d = params->getString("data"))
                    data = d->str();
                parts.push_back(prefix + data);
              }
        opMap[id] = llvm::join(parts, "_");
      }

  std::map<std::string, int64_t> dataIdx;
  std::vector<std::string> inputs = stringList(*acc, "input_data");
  std::vector<std::string> outputs = stringList(*acc, "output_data");
  for (size_t i = 0; i < inputs.size(); ++i) dataIdx[inputs[i]] = (int64_t)i;
  for (size_t i = 0; i < outputs.size(); ++i) dataIdx[outputs[i]] = (int64_t)(inputs.size() + i);

  std::vector<std::string> entries;
  for (const auto &[id, action] : opMap) {
    if (action.empty())
      continue;
    llvm::SmallVector<llvm::StringRef> parts;
    llvm::StringRef(action).split(parts, '_');
    std::vector<std::string> actions;
    bool hasSend = false, hasRecv = false;
    for (llvm::StringRef part : parts) {
      if (part.empty())
        continue;
      auto it = dataIdx.find(part.drop_front().str());
      if (it == dataIdx.end())
        continue;
      if (part.front() == 's') { actions.push_back("op_send(" + std::to_string(it->second) + ")"); hasSend = true; }
      else if (part.front() == 'r') { actions.push_back("op_recv(" + std::to_string(it->second) + ")"); hasRecv = true; }
    }
    if (actions.empty())
      continue;
    std::string key = (hasSend && hasRecv) ? "sr" : hasRecv ? "r" : "s";
    entries.push_back(key + std::to_string(id) + "=[" + llvm::join(actions, ",") + "]");
  }
  entries.push_back("reset=[]");
  hw.opcode_map = "opcode_map<" + llvm::join(entries, ",") + ">";

  // flow_pattern (default [[7], 8]) flattened -> "(s7 r8)"
  std::vector<int64_t> flow;
  std::function<bool(const llvm::json::Value &)> flatten = [&](const llvm::json::Value &v) {
    if (const auto *a = v.getAsArray()) {
      for (const auto &e : *a)
        if (!flatten(e))
          return false;
      return true;
    }
    if (auto i = v.getAsInteger()) { flow.push_back(*i); return true; }
    if (auto s = v.getAsString()) {
      int64_t x;
      if (s->getAsInteger(10, x)) return false;
      flow.push_back(x);
      return true;
    }
    return false;
  };
  if (const auto *fp = acc->get("flow_pattern")) {
    if (!flatten(*fp)) {
      err = dir + "/FX1_acc.json: flow_pattern must be a (nested) list of integers";
      return false;
    }
  } else {
    flow = {7, 8};
  }
  std::vector<std::string> tokens;
  for (int64_t id : flow) {
    auto it = opMap.find(id);
    llvm::StringRef a = it == opMap.end() ? llvm::StringRef() : llvm::StringRef(it->second);
    bool s = a.contains('s'), r = a.contains('r'); // substring test, exactly like lowering.py
    tokens.push_back(std::string(s && r ? "sr" : r ? "r" : "s") + std::to_string(id));
  }
  hw.opcode_flow = "(" + llvm::join(tokens, " ") + ")";

  // loop_permutation = [from.index(x) for x in to]
  {
    const llvm::json::Object *pm = acc->getObject("permutation_map");
    if (!pm) {
      err = dir + "/FX1_acc.json: permutation_map is required";
      return false;
    }
    std::vector<std::string> from = stringList(*pm, "from"), to = stringList(*pm, "to");
    std::vector<std::string> idx;
    for (const std::string &x : to) {
      auto it = std::find(from.begin(), from.end(), x);
      if (it == from.end()) {
        err = dir + "/FX1_acc.json: permutation_map.to entry '" + x + "' is not in permutation_map.from";
        return false;
      }
      idx.push_back(std::to_string(it - from.begin()));
    }
    hw.loop_permutation = llvm::join(idx, ",");
  }

  // ---- single source of truth: JSON vs VPFX1V2NPUTarget.h ----
  if (strict) {
    VPFX1V2NPUTarget npu;
    NPUMatrixBlock mb = npu.getMatrixBlock();
    if (hw.tile_size != mb.sa.rows || hw.tile_size != mb.sa.cols ||
        hw.a_buffer_size != (int64_t)kSramABytes || hw.b_buffer_size != (int64_t)kSramBBytes ||
        hw.c_buffer_size != (int64_t)kSramCBytes) {
      err = dir + ": hw_config disagrees with device/VP_FX1_V2.0/VPFX1V2NPUTarget.h "
                  "(tile_size / SRAM A,B,C sizes) — fix whichever one is wrong";
      return false;
    }
  }
  return true;
}

} // namespace vp_fx1_v2
