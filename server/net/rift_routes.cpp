#include "net/rift_routes.hpp"

#include "app/session.hpp"
#include "auth/rift_reward.hpp"
#include <cmath>

namespace florr::net {
AccountResponse handle_rift_reward_request(std::string_view method, std::string_view path,
                                           std::string_view authorization,
                                           std::string_view content_type, std::string_view body,
                                           store::Guests& guests, app::Sessions& sessions,
                                           std::string_view trusted_public_keys) {
  constexpr std::string_view bearer = "Bearer ";
  if (!authorization.starts_with(bearer)) return error(401, "invalid-token");
  const std::string token(authorization.substr(bearer.size()));
  if (token.size() != 64 || token.find_first_not_of("0123456789abcdef") != std::string::npos)
    return error(401, "invalid-token");
  if (guests.transient()) {
    if (path == "/world/rift/reward" && method == "GET") {
      const auto receipt = sessions.rift_receipt(token);
      return receipt.empty() ? AccountResponse{204, {}}
                             : AccountResponse{200, "{\"receipt\":" + core::quote_json(receipt) + "}"};
    }
    if (path == "/world/rift/reward/ack" && method == "POST") {
      return sessions.acknowledge_rift_receipt(token) ? AccountResponse{204, {}}
                                                     : error(404, "reward-unavailable");
    }
    return error(404, "unknown-route");
  }
  if (path != "/world/rift/redeem") return error(404, "unknown-route");
  if (method != "POST") return error(405, "method-not-allowed");
  const auto account = guests.account_for_token(token);
  if (account.empty()) {
    return error(401, "invalid-token");
  }
  if (auto failure = validate_json_body(body, content_type, 1024)) return *failure;
  core::JsonValue input;
  try { input = core::parse_json(body); }
  catch (const core::JsonError&) { return error(400, "invalid-request"); }
  const auto* receipt = input.is_object() ? input.find("receipt") : nullptr;
  if (!receipt || !receipt->is_string()) return error(400, "invalid-request");
  const auto reward = auth::RiftRewardSigner::verify(receipt->as_string(), trusted_public_keys);
  if (!reward) return error(403, "untrusted-rift-reward");
  if (!reward->valid_at(static_cast<std::int64_t>(sessions.unix_seconds() * 1000)))
    return error(403, "expired-rift-reward");
  const auto result = guests.redeem_rift_reward(account, reward->id, reward->type, reward->rarity,
                                                sessions.unix_seconds());
  if (!result.committed) return error(409, result.error);
  sessions.refresh_admin_profile(account);
  if (reward->type == 118) sessions.invalidate_forge_projection();
  if (!result.displaced_account.empty())
    sessions.refresh_admin_profile(result.displaced_account);
  return {200, std::string("{\"redeemed\":true,\"replayed\":") +
                   (result.replayed ? "true" : "false") + "}"};
}
AccountResponse handle_rift_admin_request(std::string_view method, std::string_view path,
                                          std::string_view authorization,
                                          std::string_view content_type, std::string_view body,
                                          store::Guests& guests, app::Sessions& sessions,
                                          std::string_view admin_token) {
  if (!guests.transient()) return error(404, "unknown-route");
  constexpr std::string_view bearer = "Bearer ";
  if (admin_token.empty() || !authorization.starts_with(bearer) ||
      authorization.substr(bearer.size()) != admin_token) {
    return error(401, "invalid-admin-token");
  }
  if (path == "/world/rift/admin/state") {
    if (method != "GET") return error(405, "method-not-allowed");
    return {200, sessions.rift_admin_state_json()};
  }
  if (path == "/world/rift/admin/timer") {
    if (method != "PATCH" && method != "POST") return error(405, "method-not-allowed");
    if (auto failure = validate_json_body(body, content_type, 1024)) return *failure;
    core::JsonValue input;
    try { input = core::parse_json(body); }
    catch (const core::JsonError&) { return error(400, "invalid-request"); }
    const auto* rem = input.is_object() ? input.find("remainingSeconds") : nullptr;
    if (!rem || !rem->is_number() || !std::isfinite(rem->as_number()))
      return error(400, "invalid-seconds");
    return sessions.rift_admin_set_remaining(rem->as_number())
               ? AccountResponse{200, "{\"ok\":true}"}
               : error(409, "cannot-set-timer");
  }
  if (path == "/world/rift/admin/end") {
    if (method != "POST") return error(405, "method-not-allowed");
    std::string winner;
    if (!body.empty()) {
      if (auto failure = validate_json_body(body, content_type, 1024)) return *failure;
      core::JsonValue input;
      try { input = core::parse_json(body); }
      catch (const core::JsonError&) { return error(400, "invalid-request"); }
      if (input.is_object()) {
        if (const auto* w = input.find("winner"); w && w->is_string()) winner = w->as_string();
      }
    }
    return sessions.rift_admin_end(winner)
               ? AccountResponse{200, "{\"ok\":true}"}
               : error(409, "already-ended");
  }
  if (path == "/world/rift/admin/loadout") {
    if (method != "PATCH" && method != "POST") return error(405, "method-not-allowed");
    if (auto failure = validate_json_body(body, content_type, 8192)) return *failure;
    core::JsonValue input;
    try { input = core::parse_json(body); }
    catch (const core::JsonError&) { return error(400, "invalid-request"); }
    if (!input.is_object()) return error(400, "invalid-request");
    const auto* target = input.find("target");
    const auto* items = input.find("items");
    if (!target || !target->is_string() || !items || !items->is_array())
      return error(400, "invalid-request");
    std::vector<store::EquipmentEntry> parsed;
    for (const auto& entry : items->items()) {
      if (!entry.is_object()) return error(400, "invalid-item");
      const auto* slot = entry.find("slot");
      const auto* type = entry.find("type");
      const auto* rarity = entry.find("rarity");
      if (!slot || !type || !rarity || !slot->is_number() || !type->is_number() ||
          !rarity->is_number())
        return error(400, "invalid-item");
      const auto sv = slot->as_integer();
      const auto tv = type->as_integer();
      const auto rv = rarity->as_integer();
      if (sv < 0 || sv >= 20 || tv < 0 || tv > 65535 || rv < 0 || rv > 9)
        return error(400, "invalid-item");
      parsed.push_back({static_cast<std::uint32_t>(sv), static_cast<std::uint32_t>(tv),
                        static_cast<int>(rv)});
    }
    return sessions.rift_admin_set_loadout(target->as_string(), parsed)
               ? AccountResponse{200, "{\"ok\":true}"}
               : error(404, "no-matching-player");
  }
  if (path == "/world/rift/admin/config") {
    if (method != "PATCH" && method != "POST") return error(405, "method-not-allowed");
    if (auto failure = validate_json_body(body, content_type, 1024)) return *failure;
    core::JsonValue input;
    try { input = core::parse_json(body); }
    catch (const core::JsonError&) { return error(400, "invalid-request"); }
    if (!input.is_object()) return error(400, "invalid-request");
    std::optional<double> minutes;
    std::optional<std::string> biome;
    std::optional<double> immunity;
    if (const auto* m = input.find("startMinutes")) {
      if (!m->is_number() || !std::isfinite(m->as_number())) return error(400, "invalid-minutes");
      minutes = m->as_number();
    }
    if (const auto* b = input.find("startBiome")) {
      if (!b->is_string()) return error(400, "invalid-biome");
      biome = b->as_string();
    }
    if (const auto* im = input.find("spawnImmunitySeconds")) {
      if (!im->is_number() || !std::isfinite(im->as_number())) return error(400, "invalid-immunity");
      immunity = im->as_number();
    }
    if ((minutes || biome) && !sessions.rift_admin_set_starting_config(minutes, biome))
      return error(400, "invalid-config");
    if (immunity && !sessions.rift_admin_set_starting_immunity(*immunity))
      return error(400, "invalid-immunity");
    return AccountResponse{200, "{\"ok\":true}"};
  }
  if (path == "/world/rift/admin/notice") {
    if (method != "POST") return error(405, "method-not-allowed");
    if (auto failure = validate_json_body(body, content_type, 2048)) return *failure;
    core::JsonValue input;
    try { input = core::parse_json(body); }
    catch (const core::JsonError&) { return error(400, "invalid-request"); }
    if (!input.is_object()) return error(400, "invalid-request");
    const auto* msg = input.find("message");
    if (!msg || !msg->is_string() || msg->as_string().empty() || msg->as_string().size() > 512)
      return error(400, "invalid-message");
    std::array<std::uint8_t, 3> rgb{255, 210, 120};
    if (const auto* c = input.find("color"); c && c->is_string()) {
      const auto& hex = c->as_string();
      if (hex.size() == 7 && hex[0] == '#') {
        auto hv = [](char ch) -> int {
          if (ch >= '0' && ch <= '9') return ch - '0';
          if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
          if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
          return -1;
        };
        int r1 = hv(hex[1]), r2 = hv(hex[2]), g1 = hv(hex[3]), g2 = hv(hex[4]), b1 = hv(hex[5]), b2 = hv(hex[6]);
        if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0) {
          rgb = {static_cast<std::uint8_t>(r1 * 16 + r2),
                 static_cast<std::uint8_t>(g1 * 16 + g2),
                 static_cast<std::uint8_t>(b1 * 16 + b2)};
        }
      }
    }
    const auto count = sessions.rift_admin_broadcast(msg->as_string(), rgb);
    return {200, "{\"recipients\":" + std::to_string(count) + "}"};
  }
  if (path == "/world/rift/admin/shield") {
    if (method != "PATCH" && method != "POST") return error(405, "method-not-allowed");
    if (auto failure = validate_json_body(body, content_type, 1024)) return *failure;
    core::JsonValue input;
    try { input = core::parse_json(body); }
    catch (const core::JsonError&) { return error(400, "invalid-request"); }
    const auto* val = input.is_object() ? input.find("startingShield") : nullptr;
    if (!val || !val->is_number() || !std::isfinite(val->as_number()))
      return error(400, "invalid-shield");
    return sessions.rift_admin_set_starting_shield(val->as_number())
               ? AccountResponse{200, "{\"ok\":true}"}
               : error(400, "invalid-shield");
  }
  if (path == "/world/rift/admin/starter") {
    if (method != "PATCH" && method != "POST") return error(405, "method-not-allowed");
    if (auto failure = validate_json_body(body, content_type, 8192)) return *failure;
    core::JsonValue input;
    try { input = core::parse_json(body); }
    catch (const core::JsonError&) { return error(400, "invalid-request"); }
    if (!input.is_object()) return error(400, "invalid-request");
    const auto* items = input.find("items");
    if (!items || !items->is_array()) return error(400, "invalid-request");
    std::vector<store::EquipmentEntry> parsed;
    for (const auto& entry : items->items()) {
      if (!entry.is_object()) return error(400, "invalid-item");
      const auto* slot = entry.find("slot");
      const auto* type = entry.find("type");
      const auto* rarity = entry.find("rarity");
      if (!slot || !type || !rarity || !slot->is_number() || !type->is_number() ||
          !rarity->is_number()) return error(400, "invalid-item");
      const auto sv = slot->as_integer();
      const auto tv = type->as_integer();
      const auto rv = rarity->as_integer();
      if (sv < 0 || sv >= 20 || tv < 0 || tv > 65535 || rv < 0 || rv > 9)
        return error(400, "invalid-item");
      parsed.push_back({static_cast<std::uint32_t>(sv), static_cast<std::uint32_t>(tv),
                        static_cast<int>(rv)});
    }
    return sessions.rift_admin_set_starting_loadout(parsed)
               ? AccountResponse{200, "{\"ok\":true}"}
               : error(400, "invalid-starter-loadout");
  }
  if (path == "/world/rift/admin/move") {
    if (method != "PATCH" && method != "POST") return error(405, "method-not-allowed");
    if (auto failure = validate_json_body(body, content_type, 1024)) return *failure;
    core::JsonValue input;
    try { input = core::parse_json(body); }
    catch (const core::JsonError&) { return error(400, "invalid-request"); }
    if (!input.is_object()) return error(400, "invalid-request");
    const auto* target = input.find("target");
    const auto* map = input.find("map");
    if (!target || !target->is_string() || !map || !map->is_string())
      return error(400, "invalid-request");
    return sessions.rift_admin_move_player(target->as_string(), map->as_string())
               ? AccountResponse{200, "{\"ok\":true}"}
               : error(404, "move-failed");
  }
  return error(404, "unknown-route");
}
}
