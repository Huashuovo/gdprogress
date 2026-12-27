#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/GJGameLevel.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/web.hpp>
#include <charconv>
#include <optional>
#include <string>
#include <unordered_set>
#include "ed25519.hpp"
#include "records.hpp"
#include "sha256.hpp"

using namespace geode::prelude;
using namespace progress;

namespace {
constexpr auto Host = "gdsearch.huashuovo.xyz";
constexpr auto ModVersion = "0.3.7";
// Hardcoded offline Ed25519 public key for verifying auto-update packages.
constexpr std::array<uint8_t, 32> UpdatePublicKey = {
    0xe1, 0x25, 0xfb, 0x71, 0x19, 0x13, 0x75, 0x08,
    0x86, 0xbb, 0x2e, 0x5c, 0xc8, 0xc2, 0xa4, 0x60,
    0x80, 0xdc, 0x13, 0xfc, 0x0d, 0x24, 0x47, 0xc4,
    0x12, 0xbf, 0xfd, 0xf2, 0xea, 0x96, 0x8d, 0x13
};

bool verifyUpdateSignature(
    std::string_view ver,
    std::string_view geodeVer,
    std::string_view shaHex,
    std::string_view sigHex
) {
    std::array<uint8_t, 64> sig{};
    if (!hexToBytes(sigHex, sig.data(), sig.size())) return false;
    auto payload = buildUpdateSignPayload("huashu.gdprogress", ver, geodeVer, shaHex);
    return ed25519Verify(
        UpdatePublicKey,
        reinterpret_cast<uint8_t const*>(payload.data()),
        payload.size(),
        sig
    );
}
constexpr auto PlatformKey =
#if defined(GEODE_IS_WINDOWS)
    "win";
#elif defined(GEODE_IS_ANDROID)
    "android";
#elif defined(GEODE_IS_MACOS)
    "mac";
#elif defined(GEODE_IS_IOS)
    "ios";
#else
    "";
#endif

std::string platformDisplayName(std::string_view key) {
    if (key == "win") return "Windows";
    if (key == "android") return "Android";
    if (key == "mac") return "macOS";
    if (key == "ios") return "iOS";
    return "this platform";
}

bool parsePositiveInt(std::string_view sv, int& out) {
    if (sv.empty()) return false;
    int value = 0;
    auto res = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size() || value <= 0) return false;
    out = value;
    return true;
}

bool isOnlineLevelId(int id) {
    // Online level IDs start at 128; exclude official The Challenge (3001) and The Tower (5001..5004).
    return id >= 128 && id != 3001 && (id < 5001 || id > 5004);
}

std::pair<int, int> countTimelyCompleted(GameStatsManager* stats) {
    std::unordered_set<int> weeklyIds, eventIds;
    auto recordDailyId = [&](int dailyId) {
        if (dailyId > 200000) eventIds.insert(dailyId);
        else if (dailyId > 100000) weeklyIds.insert(dailyId);
    };
    auto scanTimelyDict = [&](CCDictionary* dict) {
        if (!dict || dict->m_eDictType != CCDictionary::kCCDictStr) return;
        for (auto [key, value] : CCDictionaryExt<std::string_view, CCObject>(dict)) {
            int id = 0;
            if (parsePositiveInt(key, id)) recordDailyId(id);
        }
    };
    if constexpr (requires { stats->m_timelyStars; }) {
        scanTimelyDict(stats->m_timelyStars);
    }
    if (stats->m_completedLevels && stats->m_completedLevels->m_eDictType == CCDictionary::kCCDictStr) {
        for (auto [key, value] : CCDictionaryExt<std::string_view, CCObject>(stats->m_completedLevels)) {
            int id = 0;
            if (key.starts_with("dstar_") && parsePositiveInt(key.substr(6), id)) recordDailyId(id);
            else if (key.starts_with("ddemon_") && parsePositiveInt(key.substr(7), id)) recordDailyId(id);
        }
    }
    return {static_cast<int>(weeklyIds.size()), static_cast<int>(eventIds.size())};
}

// Use GameStatsManager::getStat(char const*) directly because getStatFromKey lacks an iOS binding.
int readStat(GameStatsManager* stats, StatKey k) {
    auto key = std::to_string(static_cast<int>(k));
    return std::max(0, stats->getStat(key.c_str()));
}

template <class Level>
bool gauntletUnlocked(Level const* level) {
    if constexpr (requires { level->m_gauntletLevelUnlocked; }) return level->m_gauntletLevelUnlocked;
    else return level->m_gauntletLevel2;
}

template <class Level>
int sessionStartUnix(Level const* level) {
    if constexpr (requires { level->m_sessionStartUnix; }) return level->m_sessionStartUnix;
    else return level->m_firstPlayedUnix;
}

bool hexKey(std::string_view s, size_t length) {
    return s.size() == length && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

bool inGameplay() {
    if (PlayLayer::get()) return true;
    if (auto gm = GameManager::get()) {
        if constexpr (requires { gm->m_levelEditorLayer; }) {
            if (gm->m_levelEditorLayer) return true;
        }
    }
    return false;
}

void notify(std::string const& text, NotificationIcon icon = NotificationIcon::Warning) {
    if (inGameplay()) return;
    Notification::create(text, icon, 3.f)->show();
}

matjson::Value profile() {
    auto gm = GameManager::get();
    auto user = GJAccountManager::get();
    auto stats = GameStatsManager::get();
    auto stat = [stats](StatKey k) { return readStat(stats, k); };
    auto name = user->m_username.empty() ? gm->m_playerName : user->m_username;
    return matjson::makeObject({
        {"username", name}, {"playerId", std::max(0, gm->m_playerUserID.value())},
        {"stars", stat(StatKey::Stars)}, {"moons", stat(StatKey::Moons)},
        {"demons", stat(StatKey::Demons)}, {"diamonds", stat(StatKey::Diamonds)},
        {"secretCoins", stat(StatKey::Coins)}, {"userCoins", stat(StatKey::UserCoins)},
        {"orbs", stat(StatKey::Orbs)}, {"attempts", stat(StatKey::Attempts)},
        {"jumps", stat(StatKey::Jumps)}, {"mapPacks", stat(StatKey::MapPacks)},
        {"gauntlets", stat(StatKey::Gauntlets)}, {"daily", stat(StatKey::DailyLevels)}
    });
}

// Optional v2 extensions stay outside the original strict profile and level objects.
matjson::Value career() {
    auto gm = GameManager::get();
    auto stats = GameStatsManager::get();
    auto stat = [stats](StatKey k) { return readStat(stats, k); };
    auto [weeklyDone, eventDone] = countTimelyCompleted(stats);
    return matjson::makeObject({
        {"completedOfficialLevels", stat(StatKey::CompletedOfficialLevels)},
        {"customLevels", stat(StatKey::CustomLevels)},
        {"destroyedPlayers", stat(StatKey::DestroyedPlayers)},
        {"likedLevels", stat(StatKey::LikedLevels)},
        {"ratedLevels", stat(StatKey::RatedLevels)},
        {"shadowShards", stat(StatKey::ShadowShards)},
        {"poisonShards", stat(StatKey::PoisonShards)},
        {"fireShards", stat(StatKey::FireShards)},
        {"iceShards", stat(StatKey::IceShards)},
        {"lavaShards", stat(StatKey::LavaShards)},
        {"keys", stat(StatKey::Keys)},
        {"orbsCollected", stat(StatKey::OrbsCollected)},
        {"earthShards", stat(StatKey::EarthShards)},
        {"bloodShards", stat(StatKey::BloodShards)},
        {"metalShards", stat(StatKey::MetalShards)},
        {"lightShards", stat(StatKey::LightShards)},
        {"soulShards", stat(StatKey::SoulShards)},
        {"diamondShards", stat(StatKey::DiamondShards)},
        {"firePath", stat(StatKey::FirePath)},
        {"icePath", stat(StatKey::IcePath)},
        {"poisonPath", stat(StatKey::PoisonPath)},
        {"shadowPath", stat(StatKey::ShadowPath)},
        {"lavaPath", stat(StatKey::LavaPath)},
        {"earthPath", stat(StatKey::EarthPath)},
        {"bloodPath", stat(StatKey::BloodPath)},
        {"metalPath", stat(StatKey::MetalPath)},
        {"lightPath", stat(StatKey::LightPath)},
        {"soulPath", stat(StatKey::SoulPath)},
        {"listsRewards", stat(StatKey::ListsRewards)},
        {"insanes", stat(StatKey::Insanes)},
        {"wraithKeys", stat(StatKey::WraithKeys)},
        {"frame", std::max(0, gm->m_playerFrame.value())},
        {"ship", std::max(0, gm->m_playerShip.value())},
        {"ball", std::max(0, gm->m_playerBall.value())},
        {"bird", std::max(0, gm->m_playerBird.value())},
        {"dart", std::max(0, gm->m_playerDart.value())},
        {"robot", std::max(0, gm->m_playerRobot.value())},
        {"spider", std::max(0, gm->m_playerSpider.value())},
        {"swing", std::max(0, gm->m_playerSwing.value())},
        {"jetpack", std::max(0, gm->m_playerJetpack.value())},
        {"color", std::max(0, gm->m_playerColor.value())},
        {"color2", std::max(0, gm->m_playerColor2.value())},
        {"glowColor", std::max(0, gm->m_playerGlowColor.value())},
        {"streak", std::max(0, gm->m_playerStreak.value())},
        {"shipFire", std::max(0, gm->m_playerShipFire.value())},
        {"deathEffect", std::max(0, gm->m_playerDeathEffect.value())},
        {"glow", gm->m_playerGlow ? 1 : 0},
        {"weekly", weeklyDone},
        {"event", eventDone}
    });
}

matjson::Value serializeBest(Best const& row) {
    auto mode = row.mode == Mode::classic ? "classic" :
                row.mode == Mode::platformer ? "platformer" : "unknown";
    return matjson::makeObject({
        {"levelId", row.id}, {"variant", row.variant}, {"mode", mode},
        {"normal", row.normal}, {"practice", row.practice},
        {"attempts", row.attempts}, {"practiceAttempts", row.practiceAttempts},
        {"coinCount", row.coinCount}, {"coins", row.coins}, {"pendingCoins", row.pendingCoins},
        {"bestMs", row.bestMs}, {"points", row.points}, {"playSeconds", row.playSeconds},
        {"first", row.first}, {"last", row.last}, {"completions", row.completions}
    });
}

class Sync : public CCObject {
    struct PendingUpdate {
        std::string version;
        std::string geode;
        std::string sha256;
        std::string signature;
        size_t size = 0;
    };

    Records records;
    bool busy = false, pairPromptOpen = false, scanned = false, reportInitial = false;
    bool legacy = false, quotaReached = false, forceProfileRefresh = false, hasProfile = false;
    bool updateChecked = false, updateDownloading = false;
    int updateDelay = 2;
    int probeCountdown = 0;
    int retry = 0, delay = 2, account = 0, profileCountdown = 0, consecutiveDrops = 0;
    size_t batchLimit = Records::limit;
    std::string token, code, warning, sentProfile;
    std::string pendingNotice, pendingRestartVersion;
    NotificationIcon pendingNoticeIcon = NotificationIcon::Warning;
    std::optional<PendingUpdate> pendingUpdate;
    matjson::Value currentProfile, currentCareer;

    void notifyOrDefer(std::string const& text, NotificationIcon icon = NotificationIcon::Warning) {
        if (inGameplay()) {
            pendingNotice = text;
            pendingNoticeIcon = icon;
            return;
        }
        notify(text, icon);
    }

    void warnOnce(std::string const& text) {
        if (inGameplay()) return;
        if (warning != text) notify(text);
        warning = text;
    }

    void showRestartPopup(std::string const& ver) {
#ifdef GEODE_IS_IOS
        createQuickPopup(
            "GD Progress Sync Updated",
            "Updated to <cg>v" + ver + "</c>!\nPlease close and reopen Geometry Dash to apply.",
            "OK", nullptr, nullptr
        );
#else
        createQuickPopup(
            "GD Progress Sync Updated",
            "Updated to <cg>v" + ver + "</c>!\nRestart Geometry Dash to apply the new version.",
            "No", "Restart now",
            [](FLAlertLayer*, bool restartNow) {
                if (restartNow) utils::game::restart(true);
            }
        );
#endif
    }

    void showUpdatePrompt(PendingUpdate upd) {
        auto ver = std::move(upd.version);
        auto geodeVer = std::move(upd.geode);
        auto sha = std::move(upd.sha256);
        auto sig = std::move(upd.signature);
        auto sizeCopy = upd.size;
        createQuickPopup(
            "GD Progress Sync Update",
            "New version <cg>v" + ver + "</c> is available (current: v" + std::string(ModVersion) +
            ").\n\nDownload and install now?",
            "No", "Yes",
            [this, ver, geodeVer, sha, sig, sizeCopy](FLAlertLayer*, bool doUpdate) {
                if (doUpdate) downloadAndInstallUpdate(ver, geodeVer, sha, sig, sizeCopy);
            }
        );
    }

    void flushDeferredUi() {
        if (inGameplay()) return;
        if (!pendingNotice.empty()) {
            auto text = std::move(pendingNotice);
            pendingNotice.clear();
            notify(text, pendingNoticeIcon);
        }
        if (!pendingRestartVersion.empty()) {
            auto ver = std::move(pendingRestartVersion);
            pendingRestartVersion.clear();
            showRestartPopup(ver);
            return;
        }
        if (pendingUpdate.has_value()) {
            auto upd = std::move(*pendingUpdate);
            pendingUpdate.reset();
            showUpdatePrompt(std::move(upd));
        }
    }

    void downloadAndInstallUpdate(
        std::string ver,
        std::string geodeVer,
        std::string expectedSha,
        std::string expectedSig,
        size_t expectedSize
    ) {
        if (updateDownloading) return;
        updateDownloading = true;
        notify("GD Sync: Downloading v" + ver + "...", NotificationIcon::Info);

        web::WebRequest req;
        req.timeout(asp::Duration::fromSecs(40)).certVerification(true).followRedirects(false);
        req.header("X-GD-Progress-Version", ModVersion);
        if (PlatformKey[0] != '\0') req.header("X-GD-Progress-Platform", PlatformKey);
        auto url = std::string("https://") + Host + "/v2/mod/package";
        async::spawn(req.get(url), [this, ver = std::move(ver), geodeVer = std::move(geodeVer),
                expectedSha = std::move(expectedSha), expectedSig = std::move(expectedSig),
                expectedSize](web::WebResponse res) {
            updateDownloading = false;
            if (res.code() != 200) {
                log::warn("GD Sync update download failed: HTTP {} ({})", res.code(), res.errorMessage());
                notifyOrDefer("GD Sync: Update failed, try again later", NotificationIcon::Warning);
                return;
            }
            auto const& bytes = res.data();
            if (bytes.size() != expectedSize || bytes.size() < 1024 ||
                bytes[0] != 0x50 || bytes[1] != 0x4b || bytes[2] != 0x03 || bytes[3] != 0x04) {
                log::warn("GD Sync update invalid package: size={} expected={}", bytes.size(), expectedSize);
                notifyOrDefer("GD Sync: Update file invalid, cancelled", NotificationIcon::Warning);
                return;
            }
            auto actualSha = sha256Hex(bytes.data(), bytes.size());
            if (actualSha != expectedSha) {
                log::warn("GD Sync update sha256 mismatch: got={} expected={}", actualSha, expectedSha);
                notifyOrDefer("GD Sync: Update checksum mismatch, cancelled", NotificationIcon::Warning);
                return;
            }
            if (!verifyUpdateSignature(ver, geodeVer, actualSha, expectedSig)) {
                log::warn("GD Sync update v{} rejected: Ed25519 signature verification failed", ver);
                notifyOrDefer("GD Sync: Update signature invalid, cancelled", NotificationIcon::Warning);
                return;
            }
            auto pkgPath = Mod::get()->getPackagePath();
            auto wr = file::writeBinarySafe(pkgPath, ByteSpan(bytes.data(), bytes.size()));
            if (!wr) {
                log::warn("GD Sync update write failed: {}", wr.unwrapErr().toString());
                notifyOrDefer("GD Sync: Could not save update", NotificationIcon::Warning);
                return;
            }
            log::info("GD Sync updated package to v{} (signature verified)", ver);
            if (inGameplay()) {
                pendingRestartVersion = ver;
                return;
            }
            showRestartPopup(ver);
        });
    }

    void checkForUpdates() {
        updateChecked = true;
        web::WebRequest req;
        req.timeout(asp::Duration::fromSecs(10)).certVerification(true).followRedirects(false);
        req.header("X-GD-Progress-Version", ModVersion);
        if (PlatformKey[0] != '\0') req.header("X-GD-Progress-Platform", PlatformKey);
        auto url = std::string("https://") + Host + "/v2/mod/latest";
        async::spawn(req.get(url), [this](web::WebResponse res) {
            if (res.code() != 200) {
                if (res.code() != 404) {
                    log::debug("GD Sync update check skipped: HTTP {} ({})", res.code(), res.errorMessage());
                }
                return;
            }
            auto data = res.json().unwrapOr(matjson::Value());
            if (!data["ok"].asBool().unwrapOr(false)) return;
            if (data["id"].asString().unwrapOr("") != "huashu.gdprogress") return;
            auto remoteVer = data["version"].asString().unwrapOr("");
            auto remoteGeode = data["geode"].asString().unwrapOr("");
            auto remoteSha = data["sha256"].asString().unwrapOr("");
            auto remoteSig = data["signature"].asString().unwrapOr("");
            auto remoteSize = data["size"].asInt().unwrapOr(0);
            if (!isNewerVersion(remoteVer, ModVersion)) return;
            if (!hexKey(remoteSha, 64) || !hexKey(remoteSig, 128) ||
                remoteSize < 1024 || remoteSize > 16 * 1024 * 1024) {
                log::warn("GD Sync update v{} skipped: missing or malformed hash/signature", remoteVer);
                return;
            }
            if (!verifyUpdateSignature(remoteVer, remoteGeode, remoteSha, remoteSig)) {
                log::warn("GD Sync update v{} rejected: invalid Ed25519 signature", remoteVer);
                return;
            }

            auto curGeode = Loader::get()->getVersion();
            if (!isGeodeCompatible(remoteGeode,
                    static_cast<int>(curGeode.getMajor()),
                    static_cast<int>(curGeode.getMinor()),
                    static_cast<int>(curGeode.getPatch()))) {
                log::info("GD Sync v{} requires Geode {}, skipping auto-update", remoteVer, remoteGeode);
                return;
            }
            if (PlatformKey[0] != '\0') {
                auto targetGd = data["gd"][PlatformKey].asString().unwrapOr("");
                auto curGd = Loader::get()->getGameVersion();
                if (!targetGd.empty() && !curGd.empty() && targetGd != curGd) {
                    log::info("GD Sync v{} targets GD {} (current {}), skipping auto-update", remoteVer, targetGd, curGd);
                    return;
                }
            }
            PendingUpdate upd{remoteVer, remoteGeode, remoteSha, remoteSig, static_cast<size_t>(remoteSize)};
            if (inGameplay()) {
                pendingUpdate = std::move(upd);
                return;
            }
            showUpdatePrompt(std::move(upd));
        });
    }

    void remember(GJGameLevel* level, bool live, int fallback = 0) {
        // Do not reject GJLevelType::Main/Default here: GD strips k21 (m_levelType) on minimized GLM_03
        // saves (k35=true), causing online levels to default to Main/Default on load. Online ID filtering
        // excludes all official Main/Challenge/Tower levels cleanly without losing stripped Saved Levels.
        if (!level || level->m_levelType == GJLevelType::Editor) return;
        int id = level->m_levelID.value();
        if (!isOnlineLevelId(id)) return;
        int timed = level->m_dailyID.value();
        if (timed < 0 || timed >= 300000 || (fallback == 1 && timed == 0)) return;
        bool gauntlet = level->m_gauntletLevel || gauntletUnlocked(level) || fallback == -1;
        int normal = std::clamp(level->m_normalPercent.value(), 0, 100);
        int practice = std::clamp(level->m_practicePercent, 0, 100);
        if (level->m_attempts.value() <= 0 && normal <= 0 && practice <= 0 &&
            level->m_practiceAttempts <= 0 && level->m_completions <= 0 && level->m_bestTime <= 0) return;

        bool plat = level->isPlatformer();
        Best row{id, plat ? Mode::platformer : Mode::classic,
            plat ? (normal == 100 ? 100 : 0) : normal, plat ? -1 : std::max(0, practice)};
        row.variant = timed > 0 ? timed : (gauntlet ? -1 : 0);
        row.attempts = std::max(0, level->m_attempts.value());
        bool tracked = level->m_deathTrackerFormatVersion > 0;
        if (tracked || level->m_practiceAttempts > 0)
            row.practiceAttempts = std::max(0, level->m_practiceAttempts);
        if (tracked || level->m_totalPlayTime > 0)
            row.playSeconds = std::max(0, level->m_totalPlayTime);
        if (tracked || level->m_completions > 0)
            row.completions = std::max(0, level->m_completions);
        row.first = std::max(0, sessionStartUnix(level));
        row.last = std::max(0, level->m_lastExitedUnix);
        if (plat) {
            if (level->m_bestTime > 0) row.bestMs = level->m_bestTime;
            if (level->m_savedPoints || level->m_bestPoints > 0)
                row.points = std::max(0, level->m_bestPoints);
        }
        row.levelVersion = std::max(-1, level->m_levelVersion);
        row.levelStars = std::max(-1, level->m_stars.value());
        row.orbCompletion = std::max(-1, level->m_orbCompletion.value());
        row.jumps = std::max(-1, level->m_jumps.value());
        row.clicks = std::max(-1, level->m_clicks.value());
        row.clicksTime = std::max(-1, level->m_clicksTime);
        row.clicksPoints = std::max(-1, level->m_clicksPoints);
        row.coinCount = std::clamp(level->m_coins, 0, 3);
        auto stats = GameStatsManager::get();
        for (int i = 0; i < row.coinCount; ++i) {
            auto key = level->getCoinKey(i + 1);
            if (!key) continue;
            if (stats->hasUserCoin(key)) row.coins |= 1 << i;
            else if (stats->hasPendingUserCoin(key)) row.pendingCoins |= 1 << i;
        }
        records.add(row, live);
    }

    void snapshot() {
        auto levels = GameLevelManager::get();
        auto stats = GameStatsManager::get();
        if (!levels->m_onlineLevels || !stats->m_completedLevels) return;
        auto scan = [this](CCDictionary* dict, int fallback) {
            if (!dict) return;
            for (auto e = dict->m_pElements; e; e = static_cast<CCDictElement*>(e->hh.next)) {
                remember(geode::cast::typeinfo_cast<GJGameLevel*>(e->getObject()), false, fallback);
            }
        };
        scan(levels->m_onlineLevels, 0);
        scan(levels->m_dailyLevels, 1);
        scan(levels->m_gauntletLevels, -1);

        // 1. Scan GameStatsManager::m_completedLevels (GS_completed):
        // Covers online (c_, star_, demon_), gauntlet (g_, gstar_, gdemon_), and historical timed (d_, e_).
        // Online level IDs start at 128; official Challenge/Tower levels (3001, 5001..5004) are excluded.
        constexpr int HistoricalTimedVariant = 300000;
        auto addUnknown = [this](int id, int normal, int variant, int stars = -1, int coins = 0) {
            Best row{id, Mode::unknown, normal, -1, variant};
            row.levelStars = stars;
            row.coins = coins;
            records.add(row);
        };

        auto completed = stats->m_completedLevels;
        if (completed->m_eDictType == CCDictionary::kCCDictStr) {
            for (auto [key, value] : CCDictionaryExt<std::string_view, CCObject>(completed)) {
                int id = 0;
                if (key.starts_with("c_") && parsePositiveInt(key.substr(2), id) && isOnlineLevelId(id)) {
                    addUnknown(id, 100, 0);
                } else if (key.starts_with("g_") && parsePositiveInt(key.substr(2), id) && isOnlineLevelId(id)) {
                    addUnknown(id, 100, -1);
                } else if (key.starts_with("d_") && parsePositiveInt(key.substr(2), id) && isOnlineLevelId(id)) {
                    addUnknown(id, 100, HistoricalTimedVariant);
                } else if (key.starts_with("e_") && parsePositiveInt(key.substr(2), id) && isOnlineLevelId(id)) {
                    addUnknown(id, 100, HistoricalTimedVariant);
                } else if (key.starts_with("demon_") && parsePositiveInt(key.substr(6), id) && isOnlineLevelId(id)) {
                    // Note: GD writes demon_<id>=1 for ALL rated completed levels (2..10 stars), not only Demons!
                    // Keep levelStars=-1 here so m_onlineStars (GS_9) fills the exact star count below.
                    addUnknown(id, 100, 0);
                } else if (key.starts_with("star_") && parsePositiveInt(key.substr(5), id) && isOnlineLevelId(id)) {
                    addUnknown(id, 100, 0);
                } else if (key.starts_with("gdemon_") && parsePositiveInt(key.substr(7), id) && isOnlineLevelId(id)) {
                    addUnknown(id, 100, -1);
                } else if (key.starts_with("gstar_") && parsePositiveInt(key.substr(6), id) && isOnlineLevelId(id)) {
                    addUnknown(id, 100, -1);
                }
            }
        }

        auto parseDictInt = [](CCObject* obj) -> int {
            if (!obj) return -1;
            if (auto s = geode::cast::typeinfo_cast<CCString*>(obj)) return s->intValue();
            if (auto n = geode::cast::typeinfo_cast<CCInteger*>(obj)) return n->getValue();
            return -1;
        };

        // 2. Scan GameStatsManager::m_onlineCurrencyScores (GS_7): permanent 2.1+ mana orb % (1..100).
        // Recovers partial & 100% progress for levels deleted from Saved Levels without duplicating Gauntlet/Timed 100% rows.
        if (stats->m_onlineCurrencyScores && stats->m_onlineCurrencyScores->m_eDictType == CCDictionary::kCCDictStr) {
            for (auto [key, value] : CCDictionaryExt<std::string_view, CCObject>(stats->m_onlineCurrencyScores)) {
                int id = 0;
                if (!parsePositiveInt(key, id) || !isOnlineLevelId(id)) continue;
                int pct = parseDictInt(value);
                if (pct > 0 && pct <= 100 && records.bestNormal(id) < pct) {
                    addUnknown(id, pct, 0);
                }
            }
        }

        // 2b. Scan GameStatsManager::m_gauntletCurrencyScores (GS_18): permanent Gauntlet mana orb % (1..100).
        // Recovers partial progress for Gauntlet levels cleared from cache.
        if constexpr (requires { stats->m_gauntletCurrencyScores; }) {
            auto gScores = stats->m_gauntletCurrencyScores;
            if (gScores && gScores->m_eDictType == CCDictionary::kCCDictStr) {
                for (auto [key, value] : CCDictionaryExt<std::string_view, CCObject>(gScores)) {
                    int id = 0;
                    if (!parsePositiveInt(key, id) || !isOnlineLevelId(id)) continue;
                    int pct = parseDictInt(value);
                    if (pct > 0 && pct <= 100 && records.bestNormalVariant(id, -1) < pct) {
                        addUnknown(id, pct, -1);
                    }
                }
            }
        }

        // 3. Scan GameStatsManager::m_verifiedUserCoins (GS_3): "<levelId>_<coinIndex>[_g|_<dailyId>]"
        // Recovers earned user coins even for levels cleared from Saved Levels.
        if (stats->m_verifiedUserCoins && stats->m_verifiedUserCoins->m_eDictType == CCDictionary::kCCDictStr) {
            for (auto [key, value] : CCDictionaryExt<std::string_view, CCObject>(stats->m_verifiedUserCoins)) {
                auto u1 = key.find('_');
                if (u1 == std::string_view::npos) continue;
                int id = 0;
                if (!parsePositiveInt(key.substr(0, u1), id) || !isOnlineLevelId(id)) continue;
                auto rest = key.substr(u1 + 1);
                auto u2 = rest.find('_');
                int coinIdx = 0;
                if (!parsePositiveInt(u2 == std::string_view::npos ? rest : rest.substr(0, u2), coinIdx) ||
                    coinIdx < 1 || coinIdx > 3) continue;
                int mask = 1 << (coinIdx - 1);
                int variant = 0;
                if (u2 != std::string_view::npos) {
                    auto suffix = rest.substr(u2 + 1);
                    if (suffix == "g") variant = -1;
                    else if (!parsePositiveInt(suffix, variant) || variant >= HistoricalTimedVariant) continue;
                }
                // User coins are only awarded upon 100% completion of that copy.
                addUnknown(id, 100, variant, -1, mask);
            }
        }

        // 4. Scan GameStatsManager::m_onlineStars (GS_9): star/moon value cache per online level ID.
        // IMPORTANT: GD writes GS_9 as soon as ANY mana orb (even 1%) is earned, NOT only on 100% completion!
        // Therefore GS_9 must ONLY enrich star counts on already-known records and NEVER create 100% completions.
        if (stats->m_onlineStars && stats->m_onlineStars->m_eDictType == CCDictionary::kCCDictStr) {
            for (auto [key, value] : CCDictionaryExt<std::string_view, CCObject>(stats->m_onlineStars)) {
                int id = 0;
                if (!parsePositiveInt(key, id) || !isOnlineLevelId(id)) continue;
                int stars = parseDictInt(value);
                if (stars > 0 && stars <= 10) {
                    records.enrichStars(id, stars);
                }
            }
        }

        scanned = true;
        reportInitial = true;
    }

    bool stillCurrent() const {
        auto mod = Mod::get();
        return (!code.empty() || mod->getSettingValue<bool>("enabled")) &&
            GJAccountManager::get()->m_accountID == account &&
            code == mod->getSettingValue<std::string>("code");
    }

    void post(std::vector<Best> batch, std::string profileText = {}, bool probe = false, bool forcePair = false) {
        auto pairing = !code.empty();
        bool basic = !pairing && legacy && !probe;
        matjson::Value body;
        body["accountId"] = account;
        web::WebRequest req;
        req.timeout(asp::Duration::fromSecs(15)).certVerification(true).followRedirects(false);
        req.header("X-GD-Progress-Version", ModVersion);
        if (PlatformKey[0] != '\0') req.header("X-GD-Progress-Platform", PlatformKey);
        if (pairing) {
            body["code"] = code;
            if (forcePair) body["force"] = true;
        } else {
            req.header("Authorization", "Bearer " + token);
            if (!profileText.empty()) {
                body["profile"] = currentProfile;
                body["career"] = currentCareer;
            }
            auto metrics = matjson::Value::array();
            auto levels = matjson::Value::array();
            for (auto const& row : batch) {
                if (!basic) {
                    levels.push(serializeBest(row));
                    auto extra = matjson::Value::array();
                    for (int value : {row.levelVersion, row.levelStars, row.orbCompletion,
                                      row.jumps, row.clicks, row.clicksTime, row.clicksPoints})
                        extra.push(value);
                    metrics.push(std::move(extra));
                }
                else if (row.variant == 0) {
                    auto v1 = serializeBest(row);
                    levels.push(matjson::makeObject({
                        {"levelId", row.id}, {"normal", row.normal}, {"practice", row.practice}, {"mode", v1["mode"]}
                    }));
                }
            }
            if (basic && levels.size() == 0) {
                records.ack(batch);
                return;
            }
            if (!basic) {
                body["metrics"] = std::move(metrics);
                body["syncing"] = records.pendingAfter(batch);
            }
            body["levels"] = std::move(levels);
        }
        req.bodyJSON(body);
        busy = true;
        auto url = std::string("https://") + Host + (pairing ? "/v1/pair" : basic ? "/v1/progress" : "/v2/progress");
        async::spawn(req.post(url), [this, pairing, basic, probe, forcePair, batch = std::move(batch),
                profileText = std::move(profileText)](web::WebResponse res) {
            busy = false;
            if (!stillCurrent()) return;
            auto mod = Mod::get();
            if (!pairing && !basic && res.code() == 404) {
                legacy = true;
                probeCountdown = 45;
                warnOnce("GD Sync: basic progress only until server update");
                return;
            }
            auto data = res.json().unwrapOr(matjson::Value());
            if (pairing && res.code() == 409) {
                auto reason = data["reason"].asString().unwrapOr("");
                auto cancelPair = [this, mod]() {
                    bool alreadyPaired = hexKey(mod->getSavedValue<std::string>("token"), 64) &&
                        Host == mod->getSavedValue<std::string>("host") &&
                        account == mod->getSavedValue<int>("account");
                    if (!alreadyPaired) mod->setSettingValue("enabled", false);
                    mod->setSettingValue("code", std::string());
                    (void)mod->saveData();
                };
                if (reason == "device_conflict" && !forcePair) {
                    auto platName = platformDisplayName(data["platform"].asString().unwrapOr(PlatformKey));
                    log::info("GD Sync pairing conflict on platform {}", platName);
                    if (inGameplay()) {
                        cancelPair();
                        notifyOrDefer("GD Sync: " + platName + " device already bound. Pair from main menu to replace.", NotificationIcon::Warning);
                        return;
                    }
                    pairPromptOpen = true;
                    createQuickPopup(
                        "Device Already Bound",
                        "A <cy>" + platName + "</c> device is already bound to your QQ.\n\nReplace the existing device?",
                        "No", "Replace",
                        [this, cancelPair](FLAlertLayer*, bool doReplace) {
                            pairPromptOpen = false;
                            if (!stillCurrent()) return;
                            if (doReplace) {
                                post({}, {}, false, true);
                            } else {
                                cancelPair();
                                notifyOrDefer("GD Sync: pairing cancelled", NotificationIcon::Info);
                            }
                        }
                    );
                    return;
                }
                log::warn("GD Sync pair conflict rejected: reason={} HTTP 409", reason);
                cancelPair();
                if (reason == "gd_account_taken") {
                    auto ownerHint = data["ownerHint"].asString().unwrapOr("");
                    if (inGameplay()) {
                        notifyOrDefer(ownerHint.empty()
                            ? "GD Sync: this GD account is already bound to another QQ"
                            : "GD Sync: GD account already bound to QQ " + ownerHint,
                            NotificationIcon::Error);
                    } else {
                        auto msg = ownerHint.empty()
                            ? std::string("This GD account is already bound to another QQ.")
                            : "This GD account is already bound to QQ <cy>" + ownerHint +
                              "</c>.\n\nUnbind it there first before pairing here.";
                        createQuickPopup("GD Account Conflict", msg, "OK", nullptr, nullptr);
                    }
                    return;
                }
                if (reason == "account_conflict") {
                    if (inGameplay()) {
                        notifyOrDefer("GD Sync: your QQ is already bound to a different GD account", NotificationIcon::Error);
                    } else {
                        createQuickPopup(
                            "GD Account Conflict",
                            "Your QQ is already bound to a different GD account.\n\nUse <cy>gdunbind</c> to clear it before binding a new GD account.",
                            "OK", nullptr, nullptr
                        );
                    }
                    return;
                }
                notifyOrDefer("GD Sync: account conflict", NotificationIcon::Error);
                return;
            }
            if (res.code() == 401 || (pairing && res.code() == 400)) {
                log::warn("GD Sync auth/pair rejected: HTTP {} ({})", res.code(), res.errorMessage());
                mod->setSettingValue("enabled", false);
                mod->setSettingValue("code", std::string());
                (void)mod->saveData();
                notifyOrDefer("GD Sync stopped. Pair again with a new code.", NotificationIcon::Error);
                return;
            }
            auto issued = data["token"].asString().unwrapOr("");
            if (res.code() != 200 || !data["ok"].asBool().unwrapOr(false) || (pairing && !hexKey(issued, 64))) {
                log::warn("GD Sync {} failed: HTTP {} ({}), batch={}",
                    pairing ? "pair" : (basic ? "v1" : "v2"), res.code(), res.errorMessage(), batch.size());
                if (!pairing && !basic && (res.code() == 413 || res.code() == 400 || res.code() == 409)) {
                    if (batch.size() > 1) {
                        batchLimit = std::max<size_t>(1, res.code() == 413 ? batch.size() / 2 : batch.size() / 4);
                        retry = 1;
                        return;
                    }
                    if (batch.size() == 1 && profileText.empty() && (res.code() == 400 || res.code() == 409)) {
                        if (consecutiveDrops < 3) {
                            auto const& r = batch[0];
                            log::warn("GD Sync dropping rejected record id={} variant={} mode={} normal={} coinCount={} coins={}",
                                r.id, r.variant, static_cast<int>(r.mode), r.normal, r.coinCount, r.coins);
                            records.drop(r.key());
                            ++consecutiveDrops;
                            batchLimit = Records::limit;
                            retry = 1;
                            return;
                        }
                        // Multiple consecutive single-row rejects indicate a server/protocol mismatch;
                        // restore queue and stop dropping.
                        records.requeue();
                        batchLimit = Records::limit;
                        consecutiveDrops = 0;
                    }
                }
                retry = delay;
                delay = std::min(60, delay * 2);
                if (res.code() == 400 || res.code() == 409)
                    warnOnce("GD Sync: server rejected stats. Contact the bot owner.");
                else warnOnce("GD Sync: server unavailable, retrying");
                return;
            }
            batchLimit = Records::limit;
            consecutiveDrops = 0;
            if (!basic) warning.clear();
            if (!pairing && !quotaReached && data["skipped"].asInt().unwrapOr(0) > 0) {
                quotaReached = true;
                notifyOrDefer("GD Sync: limit reached, some new records skipped");
            }
            delay = 2;
            if (pairing) {
                mod->setSavedValue("host", std::string(Host));
                mod->setSavedValue("account", account);
                mod->setSavedValue("token", issued);
                mod->setSettingValue("code", std::string());
                mod->setSettingValue("enabled", true);
                (void)mod->saveData();
                notifyOrDefer("GD Sync paired", NotificationIcon::Success);
            } else if (probe) {
                // A v1 ACK covered only normal online bests. Replay every variant
                // with its full metrics once this server accepts v2.
                legacy = false;
                records.requeue();
                sentProfile = profileText;
                reportInitial = true;
            } else {
                records.ack(batch);
                if (!profileText.empty()) sentProfile = profileText;
            }
        });
    }

public:
    static Sync* instance;
    void onSaved(GJGameLevel* level, bool refreshProfile = false) {
        if (scanned && code.empty() && stillCurrent()) {
            remember(level, true);
            if (refreshProfile) {
                profileCountdown = 0;
                forceProfileRefresh = true;
            }
        }
    }

    void tick(float) {
        auto mod = Mod::get();
        bool playing = inGameplay();
        if (!playing) flushDeferredUi();
        if (!updateChecked && !playing) {
            if (updateDelay > 0) {
                --updateDelay;
            } else if (mod->getSettingValue<bool>("autoUpdate")) {
                checkForUpdates();
            } else {
                updateChecked = true;
            }
        }
        if (busy || pairPromptOpen) return;
        auto currentCode = mod->getSettingValue<std::string>("code");
        bool enabled = mod->getSettingValue<bool>("enabled");
        if (!enabled && currentCode.empty()) {
            scanned = false;
            retry = 0;
            warning.clear();
            return;
        }
        int current = GJAccountManager::get()->m_accountID;
        if (code != currentCode || current != account) {
            quotaReached = false;
            legacy = false;
            code = currentCode;
            account = current;
            scanned = false;
            retry = profileCountdown = consecutiveDrops = 0;
            forceProfileRefresh = false;
            hasProfile = false;
            delay = 2;
            batchLimit = Records::limit;
            records = {};
            sentProfile.clear();
            warning.clear();
        }
        if (account <= 0) return warnOnce("GD Sync: sign in to GD first");
        if (retry > 0) { --retry; return; }
        if (!code.empty()) {
            if (!hexKey(code, 24)) return warnOnce("GD Sync: invalid pairing code");
            return post({});
        }
        token = mod->getSavedValue<std::string>("token");
        if (!hexKey(token, 64) || Host != mod->getSavedValue<std::string>("host") ||
            account != mod->getSavedValue<int>("account"))
            return warnOnce("GD Sync: pair this account first");

        if (!scanned) snapshot();
        // Avoid polling PlayLayer or refreshing attempts/jumps every few seconds during active runs;
        // savePercentage, levelComplete, and onQuit already push meaningful updates immediately.
        if (!hasProfile || forceProfileRefresh || (!playing && profileCountdown-- <= 0)) {
            currentProfile = profile();
            currentCareer = career();
            profileCountdown = 9;
            forceProfileRefresh = false;
            hasProfile = true;
        }
        auto text = currentProfile.dump(matjson::NO_INDENTATION) + currentCareer.dump(matjson::NO_INDENTATION);
        if (legacy) {
            if (--probeCountdown <= 0) return post({}, std::move(text), true);
            if (records.pending()) post(records.batch(32));
            return;
        }
        if (text == sentProfile) text.clear();
        // When isolating a rejected batch (batchLimit < limit), send levels alone first
        // so a single bad record can be quarantined without conflating profile validation.
        if (batchLimit < Records::limit && records.pending()) text.clear();
        if (records.pending() || !text.empty()) post(records.batch(batchLimit), std::move(text));
        else if (reportInitial && scanned && !playing) {
            reportInitial = false;
            if (!quotaReached) notify("GD Sync: " + std::to_string(records.size()) + " records synced", NotificationIcon::Success);
        }
    }
};
Sync* Sync::instance = nullptr;
}

class $modify(ProgressMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        if (!Sync::instance) {
            auto sync = new Sync;
            Sync::instance = sync;
            CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                schedule_selector(Sync::tick), sync, 1.f, false);
            sync->release();
        }
        return true;
    }
};

class $modify(ProgressLevel, GJGameLevel) {
    void savePercentage(int percent, bool practice, int clicks, int attempts, bool valid) {
        GJGameLevel::savePercentage(percent, practice, clicks, attempts, valid);
        if (Sync::instance) Sync::instance->onSaved(this, false);
    }
};

class $modify(ProgressPlay, PlayLayer) {
    void onQuit() {
        // GD commits playtime inside onQuit. Keep only the level alive across it.
        Ref<GJGameLevel> level = m_level;
        PlayLayer::onQuit();
        if (Sync::instance) Sync::instance->onSaved(level.data(), true);
    }

    void levelComplete() {
        Ref<GJGameLevel> level = m_level;
        PlayLayer::levelComplete();
        if (Sync::instance) Sync::instance->onSaved(level.data(), true);
    }
};
