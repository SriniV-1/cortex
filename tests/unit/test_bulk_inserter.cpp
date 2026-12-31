#include <gtest/gtest.h>
#include "etl/BulkInserter.hpp"
#include <cstdlib>
#include <future>
#include <string_view>
#include <unistd.h>

namespace cortex::etl {

class BulkInserterTest : public ::testing::Test {
protected:
    static constexpr int season = 2023;
    std::string conn;
    std::string game_id;
    std::string guard;

    void SetUp() override {
        const char* enabled = std::getenv("CORTEX_RUN_DB_TESTS");
        if (!enabled || std::string_view(enabled) != "1")
            GTEST_SKIP() << "Set CORTEX_RUN_DB_TESTS=1 to run DB integration tests";
        const char* db = std::getenv("CORTEX_TEST_DB");
        conn = db ? db : "host=localhost port=5433 dbname=cortex";
        pqxx::connection c(conn);
        pqxx::work tx(c);
        // A committed transaction ID is unique even across parallel CTest runs.
        game_id = tx.exec("SELECT (9000000000000 + txid_current())::text")[0][0].as<std::string>();
        tx.commit();
    }

    void TearDown() override {
        if (game_id.empty()) return;
        pqxx::connection c(conn);
        pqxx::work tx(c);
        if (!guard.empty()) {
            tx.exec("DROP TRIGGER IF EXISTS " + guard + " ON etl_progress");
            tx.exec("DROP FUNCTION IF EXISTS " + guard + "()");
        }
        tx.exec_params("DELETE FROM play_events WHERE game_id=$1", game_id);
        tx.exec_params("DELETE FROM etl_progress WHERE game_id=$1", game_id);
        tx.commit();
    }

    void reconcile() {
        pqxx::connection c(conn);
        pqxx::work tx(c);
        auto rows = tx.exec_params(R"(
            SELECT action_number,
                   event_id = $1::text::bigint * 10000 + action_number
                   AND occurred_at = '2024-01-01T20:00:00Z'::timestamptz
                   AND period = 1 AND period_type = 'REGULAR'
                   AND clock = 'PT10M00.00S' AND action_type = 'shot'
                   AND sub_type = '2pt' AND description = 'Test shot'
                   AND player_id = 1629029 AND team_id IS NULL
                   AND x IS NULL AND y IS NULL
                   AND score_home = action_number AND score_away = 0
                   AND order_number = action_number * 10000 AND qualifiers = '[]'::jsonb
            FROM play_events WHERE game_id=$1::text ORDER BY action_number
        )", game_id);
        ASSERT_EQ(rows.size(), 50u);
        for (int i = 0; i < 50; ++i) {
            EXPECT_EQ(rows[i][0].as<int>(), i + 1);
            EXPECT_TRUE(rows[i][1].as<bool>()) << "action " << i + 1;
        }
        auto markers = tx.exec_params(
            "SELECT season, status, event_count, error_msg FROM etl_progress WHERE game_id=$1",
            game_id);
        ASSERT_EQ(markers.size(), 1u);
        EXPECT_EQ(markers[0][0].as<int>(), season);
        EXPECT_EQ(markers[0][1].as<std::string>(), "done");
        EXPECT_EQ(markers[0][2].as<int>(), 50);
        EXPECT_TRUE(markers[0][3].is_null());
    }

    // Build a minimal PlayByPlay with n synthetic actions.
    static PlayByPlay make_pbp(const std::string& game_id, int n) {
        PlayByPlay pbp;
        pbp.game_id = game_id;
        for (int i = 1; i <= n; ++i) {
            PlayAction a{};
            a.action_number  = i;
            a.clock          = "PT10M00.00S";
            a.time_actual    = "2024-01-01T20:00:00.0Z";
            a.period         = 1;
            a.period_type    = "REGULAR";
            a.action_type    = "shot";
            a.sub_type       = "2pt";
            a.description    = "Test shot";
            a.person_id      = 1629029;
            a.score_home     = i;
            a.score_away     = 0;
            a.order_number   = i * 10000LL;
            a.qualifiers_json = "[]";
            pbp.actions.push_back(a);
        }
        return pbp;
    }
};

TEST_F(BulkInserterTest, InsertAndSkipDuplicate) {
    BulkInserter inserter(conn);
    auto pbp = make_pbp(game_id, 50);
    ASSERT_EQ(inserter.bulk_insert_play_by_play(pbp, season), 50);
    EXPECT_EQ(inserter.bulk_insert_play_by_play(pbp, season), 0);
    EXPECT_EQ(inserter.stats().games_skipped, 1);
    reconcile();
}

TEST_F(BulkInserterTest, IsGameLoaded) {
    BulkInserter inserter(conn);
    EXPECT_FALSE(inserter.is_game_loaded(game_id));
    ASSERT_EQ(inserter.bulk_insert_play_by_play(make_pbp(game_id, 50), season), 50);
    EXPECT_TRUE(inserter.is_game_loaded(game_id));
}

TEST_F(BulkInserterTest, StopBeforeCommit) {
    // Inject a database failure on the done write, after COPY has completed.
    // The trigger only fires for this fixture's synthetic game.
    pqxx::connection c(conn);
    guard = "reject_done_" + game_id;
    {
        pqxx::work tx(c);
        tx.exec("CREATE FUNCTION " + guard + "() RETURNS trigger LANGUAGE plpgsql AS $$ "
                "BEGIN RAISE EXCEPTION 'stop before commit'; END; $$");
        tx.exec("CREATE TRIGGER " + guard + " BEFORE INSERT OR UPDATE ON etl_progress "
                "FOR EACH ROW WHEN (NEW.game_id=" + tx.quote(game_id) + " AND NEW.status='done') "
                "EXECUTE FUNCTION " + guard + "()");
        tx.commit();
    }
    auto pbp = make_pbp(game_id, 50);
    BulkInserter first(conn);
    EXPECT_EQ(first.bulk_insert_play_by_play(pbp, season), 0);
    EXPECT_EQ(first.stats().errors, 1);
    EXPECT_EQ(first.stats().events_inserted, 0);
    EXPECT_FALSE(first.is_game_loaded(game_id));
    {
        pqxx::work tx(c);
        auto rows = tx.exec_params("SELECT 1 FROM play_events WHERE game_id=$1", game_id);
        EXPECT_TRUE(rows.empty()) << "rows after marker rejection=" << rows.size();
        tx.exec("DROP TRIGGER " + guard + " ON etl_progress");
        tx.exec("DROP FUNCTION " + guard + "()");
        tx.commit();
        guard.clear();
    }
    BulkInserter retry(conn);
    auto inserted = retry.bulk_insert_play_by_play(pbp, season);
    ASSERT_EQ(inserted, 50) << "rows inserted on retry=" << inserted;
    reconcile();
}

TEST_F(BulkInserterTest, StopAfterCommit) {
    auto pbp = make_pbp(game_id, 50);
    // Exit without destructors or an acknowledgement to the retrier.
    ASSERT_EXIT({
        BulkInserter writer(conn);
        _exit(writer.bulk_insert_play_by_play(pbp, season) == 50 ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
    BulkInserter retry(conn);
    EXPECT_EQ(retry.bulk_insert_play_by_play(pbp, season), 0);
    EXPECT_EQ(retry.stats().games_skipped, 1);
    reconcile();
}

TEST_F(BulkInserterTest, ConcurrentRetry) {
    const auto pbp = make_pbp(game_id, 50);
    BulkInserter first(conn), second(conn);
    std::promise<void> start;
    auto gate = start.get_future().share();
    auto load = [&](BulkInserter& writer) {
        gate.wait();
        return writer.bulk_insert_play_by_play(pbp, season);
    };
    auto a = std::async(std::launch::async, load, std::ref(first));
    auto b = std::async(std::launch::async, load, std::ref(second));
    start.set_value();
    EXPECT_EQ(a.get() + b.get(), 50);
    EXPECT_EQ(first.stats().games_skipped + second.stats().games_skipped, 1);
    EXPECT_EQ(first.stats().errors + second.stats().errors, 0);
    reconcile();
}

TEST_F(BulkInserterTest, CopyFailureThenRetry) {
    auto bad = make_pbp(game_id, 50);
    bad.actions.back().time_actual = "invalid";
    BulkInserter writer(conn);
    EXPECT_EQ(writer.bulk_insert_play_by_play(bad, season), 0);
    EXPECT_EQ(writer.stats().errors, 1);
    EXPECT_FALSE(writer.is_game_loaded(game_id));
    EXPECT_EQ(writer.bulk_insert_play_by_play(make_pbp(game_id, 50), season), 50);
    reconcile();
}

} // namespace cortex::etl
