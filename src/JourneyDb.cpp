/*
 * Released under GNU AGPL v3: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */
#include "JourneyDb.h"
#include "JourneyData.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <unordered_set>

namespace journey
{
    // ---------------------------------------------------------------------------------------- stat budgets

    uint32_t PropertyPoints::Get(int itemLevel, int quality) const
    {
        if (itemLevel <= 0 || size_t(itemLevel) >= byItemLevel.size())
            return 0;
        auto const& points = byItemLevel[size_t(itemLevel)];
        return quality >= 4 ? points[0] : quality == 3 ? points[1] : points[2];
    }

    bool ReadPropertyPoints(std::string const& dbcFile, PropertyPoints& out)
    {
        // WDBC: a header of five words, then fixed records - here the item level and three times five budgets.
        std::ifstream file(dbcFile, std::ios::binary);
        if (!file)
            return false;
        uint32_t header[5] = {};
        if (!file.read(reinterpret_cast<char*>(header), sizeof(header)) || header[0] != 0x43424457 /* WDBC */ ||
            header[2] < 16 || header[3] != header[2] * 4)
            return false;
        std::vector<uint32_t> record(header[2]);
        for (uint32_t i = 0; i < header[1]; ++i)
        {
            if (!file.read(reinterpret_cast<char*>(record.data()), header[3]))
                return false;
            uint32_t const itemLevel = record[0];
            if (itemLevel > 2000)
                continue;
            if (out.byItemLevel.size() <= itemLevel)
                out.byItemLevel.resize(itemLevel + 1, { 0, 0, 0 });
            out.byItemLevel[itemLevel] = { record[1], record[6], record[11] };
        }
        return !out.byItemLevel.empty();
    }

    bool DbcFile::Read(std::string const& file)
    {
        std::ifstream in(file, std::ios::binary);
        if (!in)
            return false;
        uint32_t header[5] = {};
        if (!in.read(reinterpret_cast<char*>(header), sizeof(header)) || header[0] != 0x43424457 /* WDBC */ ||
            !header[2] || header[3] != header[2] * 4)
            return false;
        fields = header[2];
        values.resize(size_t(header[1]) * fields);
        strings.resize(header[4]);
        if (!in.read(reinterpret_cast<char*>(values.data()), std::streamsize(values.size() * 4)) ||
            !in.read(strings.data(), std::streamsize(strings.size())))
            return false;
        rowOf.clear();
        for (size_t row = 0; row < header[1]; ++row)
            rowOf[values[row * fields]] = row;
        return true;
    }

    std::string DbcFile::String(uint32_t offset) const
    {
        if (offset >= strings.size())
            return std::string();
        return std::string(strings.c_str() + offset);
    }

    Difficulty::Difficulty()
    {
        for (int rank = 0; rank < RANKS; ++rank)
            for (int stat = 0; stat < STATS; ++stat)
            {
                general[rank][stat] = 1.0;
                for (int part = 0; part < PARTS; ++part)
                    byPart[part][rank][stat] = -1.0;
            }
        // The silver ones were no danger: rares and rare elites hit and hold out a little more.
        for (int rank : { RARE, RARE_ELITE })
        {
            general[rank][HEALTH] = 1.5;
            general[rank][DAMAGE] = 1.25;
            general[rank][SPELL] = 1.25;
        }
    }

    double Difficulty::Get(int part, int rank, int stat) const
    {
        rank = std::clamp(rank, 0, RANKS - 1);
        double const own = byPart[std::clamp(part, 0, PARTS - 1)][rank][stat];
        return own >= 0.0 ? own : general[rank][stat];
    }

    namespace
    {
        // ------------------------------------------------------------------------------------ the ledger
        //
        // Every table the module changes gets a ledger of its own in the world database: for each row it touches,
        // the original value of each column and the value the module gave it. A value somebody else changed since
        // (an update of the database) is noticed - it no longer matches what the module gave - and taken as the
        // new original. Switched off, the module gives every row its original back.

        struct Column
        {
            std::string name;
            bool real = false;
        };

        struct Ledger
        {
            std::string source;
            std::string backup;
            std::string comment;
            std::vector<std::string> keys;
            std::vector<Column> columns;
            std::vector<std::string> extras;    // read along, over `s` and `join`
            std::string join;
            std::string where;                  // which rows of the source are kept on the ledger, over `s`
            uint64_t chunk = 1000000000ULL;     // rows are read by ranges of the first key
        };

        struct Entry
        {
            Row keys;
            std::vector<double> orig;
            Row extra;
        };

        struct Tally
        {
            size_t rows = 0;
            size_t moved = 0;       // differs from the original
            size_t written = 0;     // differs from what was there
        };

        std::string Quote(std::string const& name) { return "`" + name + "`"; }

        std::string Format(double value, bool real)
        {
            char buffer[64];
            if (real)
                std::snprintf(buffer, sizeof(buffer), "%.6g", value);
            else
                std::snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(std::llround(value)));
            return buffer;
        }

        bool Same(double a, double b, bool real)
        {
            if (!real)
                return std::llround(a) == std::llround(b);
            return std::fabs(a - b) <= 1e-5 * std::max(1.0, std::fabs(a));
        }

        double Number(std::string const& text) { return text.empty() ? 0.0 : std::strtod(text.c_str(), nullptr); }
        long Int(std::string const& text) { return text.empty() ? 0 : std::strtol(text.c_str(), nullptr, 10); }

        template <typename Make>
        std::string List(size_t count, Make make, char const* separator = ", ")
        {
            std::string out;
            for (size_t i = 0; i < count; ++i)
                out += (i ? separator : "") + make(i);
            return out;
        }

        Tally Keep(Db const& db, Ledger const& ledger, std::function<std::vector<double>(Entry const&)> const& compute)
        {
            auto const& keys = ledger.keys;
            auto const& columns = ledger.columns;
            std::string const source = Quote(ledger.source), backup = Quote(ledger.backup);
            std::string const keyJoin = List(keys.size(), [&](size_t i) { return "b." + Quote(keys[i]) + " = s." + Quote(keys[i]); }, " AND ");
            // Whether a row of the source differs from what the module gave it.
            std::string const differs = "(" + List(columns.size(), [&](size_t i)
                { return "NOT (s." + Quote(columns[i].name) + " <=> b." + Quote("applied_" + columns[i].name) + ")"; }, " OR ") + ")";
            std::string const pairs = List(columns.size(), [&](size_t i)
                { return "s." + Quote(columns[i].name) + " AS " + Quote("orig_" + columns[i].name) + ", s." + Quote(columns[i].name) + " AS " + Quote("applied_" + columns[i].name); });
            std::string const keyList = List(keys.size(), [&](size_t i) { return Quote(keys[i]); });
            std::string const sKeys = List(keys.size(), [&](size_t i) { return "s." + Quote(keys[i]); });

            db.execute("CREATE TABLE IF NOT EXISTS " + backup + " (PRIMARY KEY (" + keyList + ")) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='" +
                ledger.comment + "' SELECT " + sKeys + ", " + pairs + " FROM " + source + " s LIMIT 0");
            db.execute("INSERT IGNORE INTO " + backup + " SELECT " + sKeys + ", " + List(columns.size(), [&](size_t i)
                { return "s." + Quote(columns[i].name) + ", s." + Quote(columns[i].name); }) + " FROM " + source + " s" +
                (ledger.where.empty() ? "" : " WHERE " + ledger.where));
            // Changed by somebody else since (an update of the database): a new original - for that column alone,
            // the others keep theirs. Two steps, so that no assignment depends on another of the same statement.
            db.execute("UPDATE " + backup + " b JOIN " + source + " s ON " + keyJoin + " SET " + List(columns.size(), [&](size_t i)
                { return "b." + Quote("orig_" + columns[i].name) + " = IF(s." + Quote(columns[i].name) + " <=> b." + Quote("applied_" + columns[i].name) +
                    ", b." + Quote("orig_" + columns[i].name) + ", s." + Quote(columns[i].name) + ")"; }) + " WHERE " + differs);
            db.execute("UPDATE " + backup + " b JOIN " + source + " s ON " + keyJoin + " SET " + List(columns.size(), [&](size_t i)
                { return "b." + Quote("applied_" + columns[i].name) + " = s." + Quote(columns[i].name); }) + " WHERE " + differs);

            double low = 0.0, high = -1.0;
            db.query("SELECT MIN(" + Quote(keys[0]) + "), MAX(" + Quote(keys[0]) + ") FROM " + backup, [&](Row const& row)
            {
                if (!row[0].empty())
                {
                    low = Number(row[0]);
                    high = Number(row[1]);
                }
            });

            Tally tally;
            std::string const select = "SELECT " + List(keys.size(), [&](size_t i) { return "b." + Quote(keys[i]); }) + ", " +
                List(columns.size(), [&](size_t i) { return "b." + Quote("orig_" + columns[i].name); }) + ", " +
                List(columns.size(), [&](size_t i) { return "b." + Quote("applied_" + columns[i].name); }) +
                (ledger.extras.empty() ? "" : ", " + List(ledger.extras.size(), [&](size_t i) { return ledger.extras[i]; })) +
                " FROM " + backup + " b JOIN " + source + " s ON " + keyJoin + (ledger.join.empty() ? "" : " " + ledger.join);
            std::string const insert = "INSERT INTO " + backup + " (" + keyList + ", " + List(columns.size(), [&](size_t i)
                { return Quote("orig_" + columns[i].name) + ", " + Quote("applied_" + columns[i].name); }) + ") VALUES ";
            std::string const update = " ON DUPLICATE KEY UPDATE " + List(columns.size(), [&](size_t i)
                { return Quote("applied_" + columns[i].name) + " = VALUES(" + Quote("applied_" + columns[i].name) + ")"; });

            for (double from = low; from <= high; from += double(ledger.chunk))
            {
                std::string const range = "b." + Quote(keys[0]) + " BETWEEN " + Format(from, false) + " AND " + Format(from + double(ledger.chunk) - 1, false);
                std::vector<std::string> rows;
                db.query(select + " WHERE " + range, [&](Row const& row)
                {
                    Entry entry;
                    entry.keys.assign(row.begin(), row.begin() + keys.size());
                    std::vector<double> applied(columns.size());
                    entry.orig.resize(columns.size());
                    for (size_t i = 0; i < columns.size(); ++i)
                    {
                        entry.orig[i] = Number(row[keys.size() + i]);
                        applied[i] = Number(row[keys.size() + columns.size() + i]);
                    }
                    entry.extra.assign(row.begin() + keys.size() + 2 * columns.size(), row.end());

                    std::vector<double> const next = compute(entry);
                    ++tally.rows;
                    bool moved = false, write = false;
                    for (size_t i = 0; i < columns.size(); ++i)
                    {
                        moved |= !Same(next[i], entry.orig[i], columns[i].real);
                        write |= !Same(next[i], applied[i], columns[i].real);
                    }
                    tally.moved += moved;
                    if (!write)
                        return;
                    rows.push_back("(" + List(keys.size(), [&](size_t i) { return entry.keys[i]; }) + ", " + List(columns.size(), [&](size_t i)
                        { return Format(entry.orig[i], columns[i].real) + ", " + Format(next[i], columns[i].real); }) + ")");
                });
                if (rows.empty())
                    continue;
                tally.written += rows.size();
                for (size_t i = 0; i < rows.size(); i += 1000)
                {
                    std::string values;
                    for (size_t j = i; j < std::min(rows.size(), i + 1000); ++j)
                        values += (j > i ? "," : "") + rows[j];
                    db.execute(insert + values + update);
                }
                db.execute("UPDATE " + source + " s JOIN " + backup + " b ON " + keyJoin + " SET " + List(columns.size(), [&](size_t i)
                    { return "s." + Quote(columns[i].name) + " = b." + Quote("applied_" + columns[i].name); }) +
                    " WHERE " + range + " AND " + differs);
            }
            return tally;
        }

        void Report(Db const& db, Settings const& settings, Tally const& tally, char const* what)
        {
            db.log(std::to_string(tally.moved) + " of " + std::to_string(tally.rows) + " " + what + " " +
                (settings.enabled ? "on the journey from 1 to 60" : "back at their original values") +
                " (" + std::to_string(tally.written) + " written)");
        }

        // ------------------------------------------------------------------------------------ where things are

        /// The map most spawns of each creature are on.
        std::unordered_map<uint32_t, uint32_t> SpawnMaps(Db const& db)
        {
            std::string idColumn = "id";
            db.query("SHOW COLUMNS FROM `creature` LIKE 'id1'", [&](Row const&) { idColumn = "id1"; });
            std::unordered_map<uint32_t, std::pair<uint32_t, long>> best;
            db.query("SELECT `" + idColumn + "`, `map`, COUNT(*) FROM `creature` GROUP BY `" + idColumn + "`, `map`", [&](Row const& row)
            {
                auto& known = best[uint32_t(Int(row[0]))];
                long const count = Int(row[2]);
                if (count > known.second)
                    known = { uint32_t(Int(row[1])), count };
            });
            std::unordered_map<uint32_t, uint32_t> maps;
            for (auto const& entry : best)
                maps[entry.first] = entry.second.first;
            return maps;
        }

        // ------------------------------------------------------------------------------------ creatures

        void Creatures(Db const& db, Settings const& settings, std::unordered_map<uint32_t, uint32_t> const& maps, Outcome& outcome)
        {
            std::unordered_map<uint32_t, uint32_t> heroicOf;    // a template of a heroic or raid difficulty -> its normal one
            db.query("SELECT `entry`, `difficulty_entry_1`, `difficulty_entry_2`, `difficulty_entry_3` FROM `creature_template` "
                "WHERE `difficulty_entry_1` OR `difficulty_entry_2` OR `difficulty_entry_3`", [&](Row const& row)
            {
                for (size_t i = 1; i <= 3; ++i)
                    if (uint32_t const other = uint32_t(Int(row[i])))
                        heroicOf[other] = uint32_t(Int(row[0]));
            });

            // Difficulty set by hand: for a whole map (entry 0) or a single creature; -1 = as the regulators say.
            std::string const table = settings.prefix + "_difficulty";
            db.execute("CREATE TABLE IF NOT EXISTS `" + table + "` ("
                "`map` INT UNSIGNED NOT NULL DEFAULT 0, `entry` INT UNSIGNED NOT NULL DEFAULT 0, "
                "`health` FLOAT NOT NULL DEFAULT -1, `damage` FLOAT NOT NULL DEFAULT -1, `spell` FLOAT NOT NULL DEFAULT -1, "
                "`armor` FLOAT NOT NULL DEFAULT -1, `comment` VARCHAR(255) NOT NULL DEFAULT '', PRIMARY KEY (`map`, `entry`)"
                ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='World Journey: the difficulty of a map (entry 0) or of one "
                "creature, by hand; -1 keeps what the regulators say'");
            std::unordered_map<uint32_t, std::array<double, 4>> byMap, byCreature;
            db.query("SELECT `map`, `entry`, `health`, `damage`, `spell`, `armor` FROM `" + table + "`", [&](Row const& row)
            {
                std::array<double, 4> const values{ Number(row[2]), Number(row[3]), Number(row[4]), Number(row[5]) };
                if (uint32_t const entry = uint32_t(Int(row[1])))
                    byCreature[entry] = values;
                else
                    byMap[uint32_t(Int(row[0]))] = values;
            });

            Ledger ledger;
            ledger.source = "creature_template";
            ledger.backup = settings.prefix + "_creature";
            ledger.comment = "The original levels of the creatures, and what the journey made of them";
            ledger.keys = { "entry" };
            ledger.columns = { { "minlevel" }, { "maxlevel" }, { "mingold" }, { "maxgold" }, { "exp" },
                { "HealthModifier", true }, { "DamageModifier", true }, { "ArmorModifier", true } };
            ledger.extras = { "s.`rank`" };

            Tally const tally = Keep(db, ledger, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                if (!settings.enabled)
                    return next;
                uint32_t const id = uint32_t(Int(entry.keys[0]));
                int const origMin = int(entry.orig[0]), origMax = int(entry.orig[1]), origExp = int(entry.orig[4]);
                bool const worldBoss = Int(entry.extra[0]) == 3;

                Era era;
                auto heroic = heroicOf.find(id);
                uint32_t const spawnedAs = heroic != heroicOf.end() ? heroic->second : id;
                auto map = maps.find(spawnedAs);
                if (map != maps.end())
                    era = EraOf(map->second, origMax, heroic != heroicOf.end());
                else
                    era = worldBoss && origMax <= 63 ? ERA_KEEP : EraByLevel(origMax);     // Ragnaros, summoned by his steward
                // The bosses of the old world - Azuregos, Kazzak, the dragons - stay as they are. Whatever else stands
                // above 60 in the old world was sent there from Outland or Northrend, and goes by their measure.
                if (era == ERA_CLASSIC && worldBoss)
                    era = ERA_KEEP;
                else if (era == ERA_CLASSIC && origMax > 60)
                    era = EraByLevel(origMax);

                int const newMin = Compress(origMin, era);
                int const newMax = std::max(newMin, Compress(origMax, era));
                next[0] = newMin;
                next[1] = newMax;
                next[2] = ScaleMoney(uint32_t(entry.orig[2]), origMin, newMin);
                next[3] = ScaleMoney(uint32_t(entry.orig[3]), origMax, newMax);
                // On the way, a creature of Outland or Northrend is a creature of the journey: the base stats of the old
                // world, which go up to 60 without the jumps of the later tables. The raids and heroics keep theirs -
                // they are the harder end of the journey.
                bool const onTheWay = era == ERA_CLASSIC || era == ERA_OUTLAND || era == ERA_NORTHREND;
                if (settings.journeyBaseStats && onTheWay && (newMin != origMin || newMax != origMax))
                    next[4] = 0;
                if (newMin != origMin || newMax != origMax)
                    outcome.shifts[id] = { uint8_t(origMin), uint8_t(origMax), uint8_t(newMin), uint8_t(newMax), uint8_t(origExp), uint8_t(next[4]) };

                // How hard it is: by part and rank, then by its map, then for itself.
                int const part = PartOf(era);
                int const rank = int(std::clamp<long>(Int(entry.extra[0]), 0, Difficulty::RANKS - 1));
                std::array<double, 4> factor{};
                for (int stat = 0; stat < 4; ++stat)
                    factor[stat] = settings.difficulty.Get(part, rank, stat);
                auto apply = [&](std::array<double, 4> const& set)
                {
                    for (int stat = 0; stat < 4; ++stat)
                        if (set[stat] >= 0.0)
                            factor[stat] = set[stat];
                };
                if (map != maps.end())
                {
                    auto own = byMap.find(map->second);
                    if (own != byMap.end())
                        apply(own->second);
                }
                auto own = byCreature.find(id);
                if (own != byCreature.end())
                    apply(own->second);
                next[5] = entry.orig[5] * factor[Difficulty::HEALTH];
                next[6] = entry.orig[6] * factor[Difficulty::DAMAGE];
                next[7] = entry.orig[7] * factor[Difficulty::ARMOR];
                if (std::fabs(factor[Difficulty::SPELL] - 1.0) > 1e-6)
                    outcome.spellMultipliers[id] = factor[Difficulty::SPELL];
                return next;
            });
            Report(db, settings, tally, "creatures");
        }

        // ------------------------------------------------------------------------------------ quests

        void Quests(Db const& db, Settings const& settings, std::unordered_map<uint32_t, uint32_t> const& creatureMaps,
            std::unordered_map<uint32_t, int> const& zoneShift, Outcome& outcome)
        {
            std::unordered_map<uint32_t, uint32_t> maps;    // quest -> the map of whoever or whatever starts it
            db.query("SELECT `id`, `quest` FROM `creature_queststarter`", [&](Row const& row)
            {
                auto found = creatureMaps.find(uint32_t(Int(row[0])));
                if (found != creatureMaps.end())
                    maps.emplace(uint32_t(Int(row[1])), found->second);
            });
            db.query("SELECT q.`quest`, MAX(g.`map`) FROM `gameobject_queststarter` q JOIN `gameobject` g ON g.`id` = q.`id` GROUP BY q.`quest`",
                [&](Row const& row) { maps.emplace(uint32_t(Int(row[0])), uint32_t(Int(row[1]))); });

            // What a quest gives can ask for more than its new level: a quest of the old world that leads into the
            // raids, or one of Outland that hands out what Outland's raids hand out. Such a quest stands at the level
            // of its reward. (The items are on the journey already.)
            std::unordered_map<uint32_t, int> rewardLevel;
            for (char const* column : { "RewardItem1", "RewardItem2", "RewardItem3", "RewardItem4", "RewardChoiceItemID1", "RewardChoiceItemID2",
                "RewardChoiceItemID3", "RewardChoiceItemID4", "RewardChoiceItemID5", "RewardChoiceItemID6" })
                db.query(std::string("SELECT q.`ID`, i.`RequiredLevel` FROM `quest_template` q JOIN `item_template` i ON i.`entry` = q.`") + column +
                    "` WHERE i.`class` IN (2, 4) AND i.`RequiredLevel` > 1", [&](Row const& row)
                {
                    int& level = rewardLevel[uint32_t(Int(row[0]))];
                    level = std::max(level, int(Int(row[1])));
                });

            Ledger ledger;
            ledger.source = "quest_template";
            ledger.backup = settings.prefix + "_quest";
            ledger.comment = "The original levels of the quests, and what the journey made of them";
            ledger.keys = { "ID" };
            ledger.columns = { { "QuestLevel" }, { "MinLevel" }, { "RewardMoney" } };
            ledger.extras = { "s.`QuestSortID`" };

            Tally const tally = Keep(db, ledger, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                if (!settings.enabled)
                    return next;
                int const level = int(entry.orig[0]), minLevel = int(entry.orig[1]);
                long const money = long(entry.orig[2]);
                int const reference = std::clamp(level > 0 ? level : minLevel, 0, 255);

                auto map = maps.find(uint32_t(Int(entry.keys[0])));
                Era era = map != maps.end() ? EraOf(map->second, reference, false) : EraByLevel(reference);
                if (era == ERA_CLASSIC && reference > 60)
                    era = EraByLevel(reference);        // the way to Outland and Northrend starts in the old world
                int newLevel = level > 0 ? Compress(std::min(level, 255), era) : level;
                auto reward = rewardLevel.find(uint32_t(Int(entry.keys[0])));
                if (newLevel > 0 && reward != rewardLevel.end() && reward->second > newLevel + 3)
                    newLevel = std::min(std::max(reward->second, newLevel), std::max(level, 1));
                int newMin = minLevel ? Compress(minLevel, era) : minLevel;
                // A zone set by hand takes its quests along (a quest's sort id is its zone when positive).
                long const sort = Int(entry.extra[0]);
                auto shift = sort > 0 ? zoneShift.find(uint32_t(sort)) : zoneShift.end();
                if (shift != zoneShift.end())
                {
                    int const top = CurrentShape().endgame;
                    if (newLevel > 0)
                        newLevel = std::clamp(newLevel + shift->second, 1, top);
                    if (newMin > 0)
                        newMin = std::clamp(newMin + shift->second, 1, top);
                }
                if (newLevel > 0 && newMin > newLevel)
                    newMin = newLevel;
                outcome.questParts[uint32_t(Int(entry.keys[0]))] = uint8_t(PartOf(era));
                next[0] = newLevel;
                next[1] = newMin;
                if (money > 0 && level > 0)
                    next[2] = ScaleMoney(uint32_t(money), std::min(level, 255), newLevel);
                return next;
            });
            Report(db, settings, tally, "quests");
        }

        // ------------------------------------------------------------------------------------ items

        /// What a character is worth at a level, in each game: the health of a creature of that level and game - the
        /// measure for what a potion, a meal or an elixir should give.
        struct Worth
        {
            std::vector<std::array<double, 3>> health;

            double At(int level, int expansion) const
            {
                if (health.empty())
                    return 0.0;
                auto const& row = health[size_t(std::clamp(level, 1, int(health.size()) - 1))];
                for (int e = std::clamp(expansion, 0, 2); e >= 0; --e)
                    if (row[e] > 1.0)
                        return row[e];
                return 0.0;
            }
        };

        Worth ReadWorth(Db const& db)
        {
            Worth worth;
            db.query("SELECT `level`, `basehp0`, `basehp1`, `basehp2` FROM `creature_classlevelstats` WHERE `class` = 1 ORDER BY `level`", [&](Row const& row)
            {
                size_t const level = size_t(Int(row[0]));
                if (level > 255)
                    return;
                if (worth.health.size() <= level)
                    worth.health.resize(level + 1, { 0.0, 0.0, 0.0 });
                worth.health[level] = { Number(row[1]), Number(row[2]), Number(row[3]) };
            });
            return worth;
        }

        int ExpansionOf(ItemEra era) { return era == ITEM_WOTLK ? 2 : era == ITEM_TBC ? 1 : 0; }

        void Items(Db const& db, Settings const& settings, PropertyPoints const& points, Outcome& outcome)
        {
            Worth const worth = ReadWorth(db);

            Ledger ledger;
            ledger.source = "item_template";
            ledger.backup = settings.prefix + "_item";
            ledger.comment = "The original levels and stats of the items, and what the journey made of them";
            ledger.keys = { "entry" };
            ledger.columns = { { "RequiredLevel" }, { "ItemLevel" } };
            for (int i = 1; i <= 10; ++i)
                ledger.columns.push_back({ "stat_value" + std::to_string(i) });                                  // 2..11
            ledger.columns.push_back({ "armor" });                                                              // 12
            ledger.columns.push_back({ "block" });                                                              // 13
            for (char const* name : { "dmg_min1", "dmg_max1", "dmg_min2", "dmg_max2" })
                ledger.columns.push_back({ name, true });                                                       // 14..17
            for (char const* name : { "holy_res", "fire_res", "nature_res", "frost_res", "shadow_res", "arcane_res" })
                ledger.columns.push_back({ name });                                                             // 18..23
            ledger.columns.push_back({ "SellPrice" });                                                          // 24
            ledger.columns.push_back({ "BuyPrice" });                                                           // 25
            ledger.extras = { "s.`Quality`", "s.`class`", "s.`GemProperties`", "s.`socketBonus`" };
            for (int i = 1; i <= 5; ++i)
                ledger.extras.push_back("s.`spellid_" + std::to_string(i) + "`");                                // 4..8
            for (int i = 1; i <= 5; ++i)
                ledger.extras.push_back("s.`spelltrigger_" + std::to_string(i) + "`");                           // 9..13
            // The CoA Legendary Items variants (9700000-9706399) carry the exact required and item level
            // the module validates at startup; scaling them disables its drops and powers.
            ledger.where = "s.`RequiredLevel` > 1 "
                "AND NOT (s.`entry` >= 9700000 AND s.`entry` < 9706400)";
            ledger.chunk = 50000;

            auto keepMost = [](std::unordered_map<uint32_t, double>& factors, uint32_t id, double factor)
            {
                // Shared by items of different levels: the gentler factor wins.
                auto found = factors.find(id);
                if (found == factors.end() || factor > found->second)
                    factors[id] = factor;
            };

            std::array<double, 4> endgameSum{ 0.0, 0.0, 0.0, 0.0 };
            std::array<size_t, 4> endgameCount{ 0, 0, 0, 0 };
            Tally const tally = Keep(db, ledger, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                if (!settings.enabled || !settings.items)
                    return next;
                uint32_t const id = uint32_t(Int(entry.keys[0]));
                int const required = int(entry.orig[0]), itemLevel = int(entry.orig[1]);
                int const quality = int(Int(entry.extra[0])), itemClass = int(Int(entry.extra[1]));
                bool const equipment = itemClass == 2 /* weapon */ || itemClass == 4 /* armor */;

                ItemPlan const plan = PlanItem(quality, required, itemLevel);
                bool const kept = plan.era == ITEM_KEEP;
                double statRatio = 1.0, spellRatio = 1.0;
                if (plan.requiredLevel != required || plan.itemLevel != itemLevel)
                {
                    next[0] = plan.requiredLevel;
                    if (!kept && equipment && itemLevel > 0)
                    {
                        next[1] = plan.itemLevel;
                        double const linear = double(plan.itemLevel) / double(itemLevel);
                        uint32_t const before = points.Get(itemLevel, quality), after = points.Get(plan.itemLevel, quality);
                        statRatio = before && after ? double(after) / double(before) : linear;
                        spellRatio = statRatio;
                        auto scale = [&](size_t i, double ratio)
                        {
                            if (entry.orig[i] == 0.0)
                                return;
                            double const value = std::round(entry.orig[i] * ratio);
                            next[i] = value != 0.0 ? value : (entry.orig[i] > 0 ? 1.0 : -1.0);
                        };
                        for (size_t i = 2; i <= 11; ++i)
                            scale(i, statRatio);
                        scale(12, linear);
                        scale(13, linear);
                        for (size_t i = 14; i <= 17; ++i)
                            if (entry.orig[i] != 0.0)
                                next[i] = std::max(1.0, std::round(entry.orig[i] * linear * 100.0) / 100.0);
                        for (size_t i = 18; i <= 23; ++i)
                            scale(i, statRatio);
                        next[24] = std::round(entry.orig[24] * linear * linear);
                        next[25] = std::round(entry.orig[25] * linear * linear);
                        if (plan.endgame)
                        {
                            endgameSum[plan.era] += statRatio;
                            ++endgameCount[plan.era];
                        }
                    }
                    else if (!kept && settings.consumables)
                    {
                        double const before = worth.At(required, ExpansionOf(plan.era)), after = worth.At(plan.requiredLevel, 0);
                        if (before > 0.0 && after > 0.0)
                            spellRatio = std::min(1.0, after / before);
                    }
                }

                // A gem of Outland or Northrend: its stats come from the enchantment it carries.
                if (uint32_t const gem = settings.enchantments ? uint32_t(Int(entry.extra[2])) : 0)
                    outcome.gemEras[gem] = uint8_t(id < 36000 ? ITEM_TBC : ITEM_WOTLK);
                // The spells of the item - on use, on equip, on hit - and its socket bonus go with it.
                for (size_t i = 0; i < 5; ++i)
                {
                    uint32_t const spell = uint32_t(Int(entry.extra[4 + i]));
                    long const trigger = Int(entry.extra[9 + i]);
                    if (spell && (trigger == 0 || trigger == 1 || trigger == 2 || trigger == 5))
                        keepMost(outcome.spellFactors, spell, spellRatio);
                }
                if (uint32_t const bonus = settings.enchantments ? uint32_t(Int(entry.extra[3])) : 0)
                    keepMost(outcome.enchantFactors, bonus, statRatio);
                return next;
            });

            // An older build scaled the CoA Legendary Items variants before they were excluded above.
            // Put their originals back and forget those ledger rows, so the module's exact levels stay.
            std::string const legendary = "s.`entry` >= 9700000 AND s.`entry` < 9706400";
            db.execute("UPDATE " + Quote(ledger.source) + " s JOIN " + Quote(ledger.backup) + " b ON b.`entry` = s.`entry` SET " +
                List(ledger.columns.size(), [&](size_t i) {
                    return "s." + Quote(ledger.columns[i].name) + " = b." + Quote("orig_" + ledger.columns[i].name);
                }) + " WHERE " + legendary);
            db.execute("DELETE b FROM " + Quote(ledger.backup) + " b JOIN " + Quote(ledger.source) + " s ON b.`entry` = s.`entry` WHERE " + legendary);

            for (size_t era = 0; era < endgameSum.size(); ++era)
                if (endgameCount[era])
                    outcome.endgameRatio[era] = endgameSum[era] / double(endgameCount[era]);
            Report(db, settings, tally, "items");
            if (settings.enabled)
                db.log("the top rewards of Outland keep " + std::to_string(int(std::lround(outcome.endgameRatio[ITEM_TBC] * 100))) +
                    "% of their stats, those of Northrend " + std::to_string(int(std::lround(outcome.endgameRatio[ITEM_WOTLK] * 100))) + "%" +
                    (points.Empty() ? " (no RandPropPoints.dbc: stats follow the item level)" : ""));
        }

        // ------------------------------------------------------------------------------------ trainers and battlegrounds

        void Trainers(Db const& db, Settings const& settings)
        {
            // Riding and the professions; the class trainers teach the classes as CoA made them.
            Ledger ledger;
            ledger.source = "trainer_spell";
            ledger.backup = settings.prefix + "_trainer_spell";
            ledger.comment = "The original levels of riding and the professions, and what the journey made of them";
            ledger.keys = { "TrainerId", "SpellId" };
            ledger.columns = { { "ReqLevel" } };
            ledger.where = "s.`ReqLevel` > 0 AND s.`TrainerId` IN (SELECT `Id` FROM `trainer` WHERE `Type` IN (1, 2))";

            Tally const tally = Keep(db, ledger, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                if (!settings.enabled || !settings.trainers)
                    return next;
                int const level = int(entry.orig[0]);
                long const spell = Int(entry.keys[1]);
                // Expert riding: flying, once at the doors of Outland.
                next[0] = spell == 34090 ? Outland(level) : Compress(level, ERA_CLASSIC);
                return next;
            });
            Report(db, settings, tally, "trainer spells");
        }

        void Battlegrounds(Db const& db, Settings const& settings)
        {
            // The Eye of the Storm, the Strand of the Ancients, the Isle of Conquest: open at 60.
            Ledger ledger;
            ledger.source = "battleground_template";
            ledger.backup = settings.prefix + "_battleground";
            ledger.comment = "The original entry levels of the battlegrounds, and what the journey made of them";
            ledger.keys = { "ID" };
            ledger.columns = { { "MinLvl" } };
            ledger.where = "s.`MinLvl` > 60";

            Tally const tally = Keep(db, ledger, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                if (settings.enabled && settings.battlegrounds)
                    next[0] = std::min(entry.orig[0], 60.0);
                return next;
            });
            Report(db, settings, tally, "battlegrounds");
        }

        /// Manastorm (CoA's endless dungeon) hands out a cache by the character's level on its normal track, one per band of the
        /// old levels (11-24, 25-30 ... 51-59). Its gear is the old world's, which the journey has moved to its own levels, so
        /// the bands move the same way; the last band below 60 reaches up to 59, so a character in Outland's or Northrend's
        /// levels still gets the best cache there is. The band of 60 stays (at 60 Manastorm runs its endgame track).
        void ManastormCaches(Db const& db, Settings const& settings)
        {
            bool present = false;
            db.query("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'manastorm_cache_bracket'",
                [&](Row const& row) { present = Int(row[0]) > 0; });
            if (!present)
                return;

            Ledger ledger;
            ledger.source = "manastorm_cache_bracket";
            ledger.backup = settings.prefix + "_manastorm_cache";
            ledger.comment = "The original level bands of the Manastorm caches, and what the journey made of them";
            ledger.keys = { "bracket_id" };
            ledger.columns = { { "min_value" }, { "max_value" } };
            ledger.where = "s.`track` = 1 AND s.`selector_kind` = 1 AND s.`max_value` < 60";

            Tally const tally = Keep(db, ledger, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                if (!settings.enabled || !settings.items)
                    return next;
                int const low = int(entry.orig[0]), high = int(entry.orig[1]);
                int const from = Classic(low);
                int const to = high >= 59 ? 59 : std::max(from, Classic(high + 1) - 1);
                next[0] = from;
                next[1] = to;
                return next;
            });
            Report(db, settings, tally, "Manastorm cache bands");
        }

        bool TableExists(Db const& db, char const* name)
        {
            bool present = false;
            db.query(std::string("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = '") + name + "'",
                [&](Row const& row) { present = Int(row[0]) > 0; });
            return present;
        }

        /// The Call Board caches of CoA. Which cache the progress bar pays is chosen by the highest average item level a
        /// character has worn (ascension_callboard_cache_tier: 40, 55, 60 ...), and what a cache holds by the item levels of
        /// its rewards (ascension_callboard_cache_reward). Both are the old item levels; the journey has moved the gear of
        /// the old world's dungeons down with the levels, so a character at the end of the old world (about 38) never
        /// reached the thresholds and got the better caches only at 60 - full of gear for 38. The rewards take the item
        /// level their item has on the journey, and each threshold moves down as far as the lowest reward of its cache did:
        /// the raids of the old world stay at 60, and so do their caches.
        void CallboardCaches(Db const& db, Settings const& settings)
        {
            if (!TableExists(db, "ascension_callboard_cache_reward") || !TableExists(db, "ascension_callboard_cache_tier"))
                return;
            bool const on = settings.enabled && settings.items;
            std::string const items = settings.prefix + "_item";
            bool const itemLedger = TableExists(db, items.c_str());

            // what the lowest reward of each cache was, and what it is on the journey
            std::map<uint32_t, std::pair<int, int>> lowest;    // cache -> (original, journey)
            Ledger rewards;
            rewards.source = "ascension_callboard_cache_reward";
            rewards.backup = settings.prefix + "_callboard_reward";
            rewards.comment = "The original item levels of the Call Board cache rewards, and what the journey made of them";
            rewards.keys = { "CacheItemId", "RewardItemId" };
            rewards.columns = { { "RewardItemLevel" } };
            if (itemLedger)
            {
                rewards.join = "LEFT JOIN `" + items + "` bi ON bi.`entry` = s.`RewardItemId`";
                rewards.extras = { "bi.`orig_ItemLevel`", "bi.`applied_ItemLevel`" };
            }
            Tally const rewardTally = Keep(db, rewards, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                int const original = int(entry.orig[0]);
                if (on && itemLedger && entry.extra.size() >= 2 && !entry.extra[0].empty())
                {
                    double const from = Number(entry.extra[0]), to = Number(entry.extra[1]);
                    if (from > 0 && to > 0 && to < from)
                        next[0] = std::max(1.0, std::round(original * to / from));
                }
                auto& f = lowest.try_emplace(uint32_t(Int(entry.keys[0])), original, int(next[0])).first->second;
                f.first = std::min(f.first, original);
                f.second = std::min(f.second, int(next[0]));
                return next;
            });
            Report(db, settings, rewardTally, "Call Board cache rewards");

            // the thresholds in their original order; ItemLevel is the table's key, so a moved threshold may never meet
            // another one's original (the rows are written in one statement, and written back the same way)
            std::string const tierBackup = settings.prefix + "_callboard_tier";
            std::vector<std::pair<uint32_t, int>> tiers;         // cache, original threshold
            std::map<uint32_t, int> current;                     // cache, the threshold the table holds now
            bool const backedUp = TableExists(db, tierBackup.c_str());
            db.query(backedUp
                ? "SELECT s.`CacheItemId`, COALESCE(b.`orig_ItemLevel`, s.`ItemLevel`), s.`ItemLevel` FROM `ascension_callboard_cache_tier` s "
                  "LEFT JOIN `" + tierBackup + "` b ON b.`CacheItemId` = s.`CacheItemId`"
                : std::string("SELECT `CacheItemId`, `ItemLevel`, `ItemLevel` FROM `ascension_callboard_cache_tier`"),
                [&](Row const& row)
                {
                    tiers.emplace_back(uint32_t(Int(row[0])), int(Int(row[1])));
                    current[uint32_t(Int(row[0]))] = int(Int(row[2]));
                });
            std::sort(tiers.begin(), tiers.end(), [](auto const& a, auto const& b) { return a.second < b.second; });
            std::set<int> taken;                                 // every original and every value held now
            for (auto const& t : tiers)
                taken.insert(t.second);
            for (auto const& c : current)
                taken.insert(c.second);
            std::map<uint32_t, int> moved;
            int previous = -1;
            for (auto const& [cache, original] : tiers)
            {
                int target = original;
                auto f = lowest.find(cache);
                if (on && original > 0 && f != lowest.end())
                    target = original - std::max(0, f->second.first - f->second.second);
                target = std::clamp(target, previous + 1, std::max(original, previous + 1));
                while (target < original && taken.count(target) && target != current[cache])
                    ++target;
                moved[cache] = target;
                previous = target;
            }

            Ledger thresholds;
            thresholds.source = "ascension_callboard_cache_tier";
            thresholds.backup = tierBackup;
            thresholds.comment = "The original item level thresholds of the Call Board caches, and what the journey made of them";
            thresholds.keys = { "CacheItemId" };
            thresholds.columns = { { "ItemLevel" } };
            Tally const tierTally = Keep(db, thresholds, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                auto m = moved.find(uint32_t(Int(entry.keys[0])));
                if (m != moved.end())
                    next[0] = m->second;
                return next;
            });
            Report(db, settings, tierTally, "Call Board cache thresholds");
        }

        /// The enchantments the professions teach beyond the old world: which game they belong to, by the skill.
        void Crafts(Db const& db, Outcome& outcome)
        {
            auto note = [&](uint32_t spell, long rank)
            {
                if (spell && rank > 300)
                    outcome.craftEras[spell] = uint8_t(rank > 375 ? ITEM_WOTLK : ITEM_TBC);
            };
            db.query("SELECT `SpellId`, MAX(`ReqSkillRank`) FROM `trainer_spell` WHERE `ReqSkillLine` > 0 AND `ReqSkillRank` > 300 GROUP BY `SpellId`",
                [&](Row const& row) { note(uint32_t(Int(row[0])), Int(row[1])); });
            db.query("SELECT `RequiredSkillRank`, `spellid_1`, `spelltrigger_1`, `spellid_2`, `spelltrigger_2`, `spellid_3`, `spelltrigger_3` "
                "FROM `item_template` WHERE `class` = 9 AND `RequiredSkillRank` > 300", [&](Row const& row)
            {
                for (size_t i = 1; i + 1 < row.size(); i += 2)
                    if (Int(row[i + 1]) == 6)       // learn
                        note(uint32_t(Int(row[i])), Int(row[0]));
            });
        }

        // ------------------------------------------------------------------------------------ zones and bots

        /// How far a zone set by hand moved from where the journey would have put it.
        std::unordered_map<uint32_t, int> ZoneShift()
        {
            std::unordered_map<uint32_t, int> shift;
            for (ZoneData const& zone : Zones)
                if (int const delta = ZoneEntry(zone.zone, zone.part, zone.originalEntry, true) - ZoneEntry(zone.zone, zone.part, zone.originalEntry, false))
                    shift[zone.zone] = delta;
            return shift;
        }

        int ByPart(int level, int part)
        {
            return part == 1 ? Outland(level) : part == 2 ? Northrend(level) : Classic(std::min(level, 63));
        }

        /// The zones as the journey has them - for the random bots (read by the module's Playerbots patch) and the
        /// world map of the client - and the levels the bots take from it.
        void Places(Db const& db, Settings const& settings, std::unordered_map<uint32_t, int> const& zoneShift, Outcome& outcome)
        {
            std::string const zones = settings.prefix + "_zone", bot = settings.prefix + "_bot";
            db.execute("CREATE TABLE IF NOT EXISTS `" + zones + "` (`zone` INT UNSIGNED NOT NULL PRIMARY KEY, `map` INT UNSIGNED NOT NULL DEFAULT 0, "
                "`part` TINYINT UNSIGNED NOT NULL DEFAULT 0, `key` VARCHAR(64) NOT NULL DEFAULT '', `original_entry` TINYINT UNSIGNED NOT NULL DEFAULT 0, "
                "`entry` TINYINT UNSIGNED NOT NULL DEFAULT 0, `bot_min` TINYINT UNSIGNED NOT NULL DEFAULT 0, `bot_max` TINYINT UNSIGNED NOT NULL DEFAULT 0"
                ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='World Journey: the zones at the levels of the journey, rewritten at every start'");
            db.execute("CREATE TABLE IF NOT EXISTS `" + bot + "` (`name` VARCHAR(32) NOT NULL PRIMARY KEY, `value` INT NOT NULL DEFAULT 0"
                ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='World Journey: what the random bots take from the journey, rewritten at every start'");
            std::string const levels = settings.prefix + "_level";
            db.execute("CREATE TABLE IF NOT EXISTS `" + levels + "` (`part` TINYINT UNSIGNED NOT NULL, `original` TINYINT UNSIGNED NOT NULL, "
                "`level` TINYINT UNSIGNED NOT NULL, PRIMARY KEY (`part`, `original`)) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 "
                "COMMENT='World Journey: an original level of each part at its level of the journey (bots), rewritten at every start'");
            db.execute("DELETE FROM `" + zones + "`");
            db.execute("DELETE FROM `" + bot + "`");
            db.execute("DELETE FROM `" + levels + "`");

            Shape const& shape = CurrentShape();
            int const top = shape.endgame;
            auto& mounts = outcome.mountLevels;
            if (settings.enabled && settings.trainers)
                mounts = { Compress(20, ERA_CLASSIC), Compress(40, ERA_CLASSIC), Outland(60), Outland(70) };
            if (!settings.enabled)
                return;

            struct Place { uint32_t map = 0; int part = 0; std::string key; int original = 0; int entry = 0; int botMin = 0; int botMax = 0; };
            std::map<uint32_t, Place> places;
            for (ZoneData const& zone : Zones)
            {
                Place& place = places[zone.zone];
                place.map = zone.map;
                place.part = zone.part;
                place.key = zone.key;
                place.original = zone.originalEntry;
                place.entry = ZoneEntry(zone.zone, zone.part, zone.originalEntry);
            }
            for (BotZoneData const& zone : BotZones)
            {
                Place& place = places[zone.zone];
                if (!place.entry)
                {
                    place.part = zone.part;
                    place.original = zone.originalMin;
                    place.entry = std::clamp(ByPart(zone.originalMin, zone.part), 1, top);
                }
                auto shift = zoneShift.find(zone.zone);
                int const delta = shift != zoneShift.end() ? shift->second : 0;
                place.botMin = std::clamp(ByPart(zone.originalMin, zone.part) + delta, 1, top);
                place.botMax = std::clamp(ByPart(zone.originalMax, zone.part) + delta, place.botMin, top);
                if (zone.zone == 4080 && shape.outland)
                {
                    place.botMin = std::max(1, top - 5);     // the Isle of Quel'Danas
                    place.botMax = top;
                }
            }
            std::string levelRows;
            for (int part = 0; part <= 2; ++part)
                for (int original = 1; original <= 83; ++original)
                    levelRows += std::string(levelRows.empty() ? "" : ",") + "(" + std::to_string(part) + "," + std::to_string(original) + "," +
                        std::to_string(std::clamp(ByPart(original, part), 1, top)) + ")";
            db.execute("INSERT INTO `" + levels + "` (`part`, `original`, `level`) VALUES " + levelRows);

            std::vector<std::string> rows;
            for (auto const& [zone, place] : places)
                rows.push_back("(" + std::to_string(zone) + "," + std::to_string(place.map) + "," + std::to_string(place.part) + ",'" + place.key + "'," +
                    std::to_string(place.original) + "," + std::to_string(place.entry) + "," + std::to_string(place.botMin) + "," +
                    std::to_string(place.botMax) + ")");
            std::string values;
            for (std::string const& row : rows)
                values += (values.empty() ? "" : ",") + row;
            if (!values.empty())
                db.execute("INSERT INTO `" + zones + "` (`zone`, `map`, `part`, `key`, `original_entry`, `entry`, `bot_min`, `bot_max`) VALUES " + values);
            db.execute("INSERT INTO `" + bot + "` (`name`, `value`) VALUES ('max_level', 60), ('ground_mount', " + std::to_string(mounts[0]) +
                "), ('fast_ground_mount', " + std::to_string(mounts[1]) + "), ('fly_mount', " + std::to_string(mounts[2]) +
                "), ('fast_fly_mount', " + std::to_string(mounts[3]) + ")");
        }

        // ------------------------------------------------------------------------------------ spells of items

        std::string Escape(std::string const& text)
        {
            std::string out;
            out.reserve(text.size() + 8);
            for (char c : text)
                switch (c)
                {
                    case '\\': out += "\\\\"; break;
                    case '\'': out += "\\'"; break;
                    case '\0': out += "\\0"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\x1a': out += "\\Z"; break;
                    default: out += c;
                }
            return out;
        }

        int LevelOf(int level)
        {
            return level > 1 ? Compress(level, ERA_CLASSIC) : level;
        }

        /// The spells of items, scaled where the server reads them and the client sees them: in spell_dbc, whose
        /// rows CoA sends to the client at login - so a potion's tooltip says what the potion does. A spell that is
        /// not in spell_dbc yet is copied there from the server's Spell.dbc, and taken out again when it is no
        /// longer scaled.
        void Spells(Db const& db, Settings const& settings, DbcFile const& dbc, Outcome& outcome)
        {
            std::string const owned = settings.prefix + "_spell_owned", wanted = settings.prefix + "_spell_wanted";
            db.execute("CREATE TABLE IF NOT EXISTS `" + owned + "` (`ID` INT UNSIGNED NOT NULL PRIMARY KEY) ENGINE=InnoDB "
                "COMMENT='World Journey: the rows of spell_dbc the module copied from Spell.dbc'");
            db.execute("CREATE TABLE IF NOT EXISTS `" + wanted + "` (`ID` INT UNSIGNED NOT NULL PRIMARY KEY, `factor` FLOAT NOT NULL DEFAULT 1) "
                "ENGINE=InnoDB COMMENT='World Journey: the spells of items it scales in spell_dbc, rewritten at every start'");
            db.execute("DELETE FROM `" + wanted + "`");

            // The columns of spell_dbc, which are the fields of Spell.dbc in order.
            std::vector<std::pair<std::string, std::string>> columns;   // data type, column type
            db.query("SELECT `DATA_TYPE`, `COLUMN_TYPE` FROM information_schema.`COLUMNS` WHERE `TABLE_SCHEMA` = DATABASE() "
                "AND `TABLE_NAME` = 'spell_dbc' ORDER BY `ORDINAL_POSITION`", [&](Row const& row) { columns.emplace_back(row[0], row[1]); });
            bool const usable = settings.enabled && settings.tooltips && dbc.fields >= 234 && columns.size() == dbc.fields;
            if (settings.enabled && settings.tooltips && !usable)
                db.log("the spells of items are scaled in memory only - " + std::string(dbc.fields ? "Spell.dbc and spell_dbc do not match" :
                    "no Spell.dbc") + ", so their tooltips keep the old numbers");

            std::unordered_map<uint32_t, double> factors;
            if (usable)
            {
                std::vector<uint32_t> pending;
                auto note = [&](uint32_t id, double factor)
                {
                    auto found = factors.find(id);
                    if (!id || (found != factors.end() && found->second >= factor))
                        return;
                    factors[id] = factor;
                    pending.push_back(id);
                };
                for (auto const& [id, factor] : outcome.spellFactors)
                    note(id, factor);
                while (!pending.empty())
                {
                    uint32_t const id = pending.back();
                    pending.pop_back();
                    if (!dbc.Has(id))
                        continue;
                    double const factor = factors[id];
                    for (uint32_t e = 0; e < 3; ++e)
                    {
                        uint32_t const effect = dbc.Get(id, 71 + e), aura = dbc.Get(id, 95 + e);
                        if (IsTriggerEffect(effect, aura))
                            note(dbc.Get(id, 116 + e), factor);
                        else if (IsEnchantEffect(effect) && settings.enchantments && int32_t(dbc.Get(id, 110 + e)) > 0)
                        {
                            uint32_t const enchant = dbc.Get(id, 110 + e);
                            auto known = outcome.enchantFactors.find(enchant);
                            if (known == outcome.enchantFactors.end() || factor > known->second)
                                outcome.enchantFactors[enchant] = factor;
                        }
                    }
                }
                for (auto it = factors.begin(); it != factors.end();)
                {
                    bool amount = false;
                    if (dbc.Has(it->first))
                        for (uint32_t e = 0; e < 3; ++e)
                            amount |= IsAmountEffect(dbc.Get(it->first, 71 + e), dbc.Get(it->first, 95 + e));
                    if (it->second >= 0.999 || !amount)
                        it = factors.erase(it);
                    else
                        ++it;
                }
            }

            std::vector<std::string> rows;
            for (auto const& [id, factor] : factors)
                rows.push_back("(" + std::to_string(id) + "," + Format(factor, true) + ")");
            for (size_t i = 0; i < rows.size(); i += 1000)
            {
                std::string values;
                for (size_t j = i; j < std::min(rows.size(), i + 1000); ++j)
                    values += (j > i ? "," : "") + rows[j];
                db.execute("INSERT INTO `" + wanted + "` (`ID`, `factor`) VALUES " + values);
            }

            // Copy what spell_dbc does not have yet.
            std::set<uint32_t> present;
            db.query("SELECT s.`ID` FROM `spell_dbc` s JOIN `" + wanted + "` w ON w.`ID` = s.`ID`", [&](Row const& row) { present.insert(uint32_t(Int(row[0]))); });
            size_t copied = 0;
            std::string copies, marks;
            auto flush = [&]()
            {
                if (copies.empty())
                    return;
                db.execute("INSERT INTO `spell_dbc` VALUES " + copies);
                db.execute("INSERT IGNORE INTO `" + owned + "` (`ID`) VALUES " + marks);
                copies.clear();
                marks.clear();
            };
            for (auto const& [id, factor] : factors)
            {
                if (present.count(id))
                    continue;
                std::string row = "(";
                for (uint32_t field = 0; field < dbc.fields; ++field)
                {
                    uint32_t const raw = dbc.Get(id, field);
                    std::string const& type = columns[field].first;
                    if (field)
                        row += ",";
                    if (type == "float")
                    {
                        float value;
                        std::memcpy(&value, &raw, sizeof(value));
                        char buffer[48];
                        std::snprintf(buffer, sizeof(buffer), "%.9g", double(value));
                        row += buffer;
                    }
                    else if (type == "varchar" || type == "text" || type == "char" || type == "mediumtext")
                        row += "'" + Escape(dbc.String(raw)) + "'";
                    else if (columns[field].second.find("unsigned") != std::string::npos)
                        row += std::to_string(raw);
                    else
                        row += std::to_string(int32_t(raw));
                }
                row += ")";
                copies += (copies.empty() ? "" : ",") + row;
                marks += (marks.empty() ? "(" : ",(") + std::to_string(id) + ")";
                ++copied;
                if (copied % 200 == 0)
                    flush();
            }
            flush();

            Ledger ledger;
            ledger.source = "spell_dbc";
            ledger.backup = settings.prefix + "_spell";
            ledger.comment = "The original numbers of the spells of items, and what the journey made of them";
            ledger.keys = { "ID" };
            ledger.columns = { { "MaxLevel" }, { "BaseLevel" }, { "SpellLevel" } };
            for (int e = 1; e <= 3; ++e)
                ledger.columns.push_back({ "EffectDieSides_" + std::to_string(e) });                     // 3..5
            for (int e = 1; e <= 3; ++e)
                ledger.columns.push_back({ "EffectRealPointsPerLevel_" + std::to_string(e), true });     // 6..8
            for (int e = 1; e <= 3; ++e)
                ledger.columns.push_back({ "EffectBasePoints_" + std::to_string(e) });                   // 9..11
            for (int e = 1; e <= 3; ++e)
                ledger.extras.push_back("s.`Effect_" + std::to_string(e) + "`");
            for (int e = 1; e <= 3; ++e)
                ledger.extras.push_back("s.`EffectAura_" + std::to_string(e) + "`");
            ledger.where = "s.`ID` IN (SELECT `ID` FROM `" + wanted + "`)";

            Tally const tally = Keep(db, ledger, [&](Entry const& entry)
            {
                std::vector<double> next = entry.orig;
                auto factor = factors.find(uint32_t(Int(entry.keys[0])));
                if (factor == factors.end())
                    return next;
                double const f = factor->second;
                if (entry.orig[0] > 60)
                    next[0] = LevelOf(int(entry.orig[0]));
                next[1] = LevelOf(int(entry.orig[1]));
                next[2] = LevelOf(int(entry.orig[2]));
                for (size_t e = 0; e < 3; ++e)
                {
                    if (!IsAmountEffect(uint32_t(Int(entry.extra[e])), uint32_t(Int(entry.extra[3 + e]))))
                        continue;
                    // The amount of an effect is BasePoints + 1 .. BasePoints + DieSides.
                    long const dieSides = std::lround(entry.orig[3 + e]), basePoints = std::lround(entry.orig[9 + e]);
                    long const low = basePoints + (dieSides ? 1 : 0);
                    long const newLow = std::lround(low * f);
                    long const newSides = dieSides > 1 ? std::max(1L, std::lround(dieSides * f)) : dieSides;
                    next[3 + e] = double(newSides);
                    next[6 + e] = entry.orig[6 + e] * f;
                    next[9 + e] = double(newLow - (newSides ? 1 : 0));
                }
                return next;
            });

            // What is no longer scaled and was only copied: out again (the ledger has just given it its originals).
            db.execute("DELETE s FROM `spell_dbc` s JOIN `" + owned + "` o ON o.`ID` = s.`ID` WHERE o.`ID` NOT IN (SELECT `ID` FROM `" + wanted + "`)");
            db.execute("DELETE FROM `" + ledger.backup + "` WHERE `ID` NOT IN (SELECT `ID` FROM `" + wanted + "`) AND `ID` IN (SELECT `ID` FROM `" + owned + "`)");
            db.execute("DELETE FROM `" + owned + "` WHERE `ID` NOT IN (SELECT `ID` FROM `" + wanted + "`)");

            for (auto const& [id, factor] : factors)
                outcome.tooltipSpells.insert(id);
            if (usable)
                db.log(std::to_string(factors.size()) + " spell(s) of items scaled in spell_dbc, " + std::to_string(copied) +
                    " copied there from Spell.dbc (" + std::to_string(tally.written) + " written)");
        }
    }

    void Run(Db const& db, Settings const& settings, PropertyPoints const& points, DbcFile const& spellDbc, Outcome& outcome)
    {
        std::unordered_map<uint32_t, uint32_t> const maps = SpawnMaps(db);
        std::unordered_map<uint32_t, int> const zoneShift = settings.enabled ? ZoneShift() : std::unordered_map<uint32_t, int>();
        Creatures(db, settings, maps, outcome);
        Items(db, settings, points, outcome);
        Quests(db, settings, maps, zoneShift, outcome);
        Trainers(db, settings);
        Battlegrounds(db, settings);
        ManastormCaches(db, settings);
        CallboardCaches(db, settings);
        if (settings.enabled && settings.enchantments)
            Crafts(db, outcome);
        Spells(db, settings, spellDbc, outcome);
        Places(db, settings, zoneShift, outcome);
    }
}
