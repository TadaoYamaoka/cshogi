#include "osl_dfpn.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <deque>
#include <fstream>
#include <forward_list>
#include <limits>
#include <memory>
#if defined(__has_include)
#if __has_include(<memory_resource>)
#include <memory_resource>
#endif
#endif
#ifndef CSHOGI_OSL_DFPN_HAS_PMR
#if defined(__cpp_lib_memory_resource) && !defined(__APPLE__)
#define CSHOGI_OSL_DFPN_HAS_PMR 1
#else
#define CSHOGI_OSL_DFPN_HAS_PMR 0
#endif
#endif
#ifndef CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL
#if defined(__has_include)
#if __has_include(<optional>)
#define CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL 1
#else
#define CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL 0
#endif
#else
#define CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL 0
#endif
#endif
#if CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL
#include <optional>
#endif
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#endif

#include "generateMoves.hpp"

using ns_dfpn::ProofDisproof;

namespace {
    constexpr size_t kMoveBufferSize = MaxLegalMoves;
    constexpr size_t kCheckOrEscapeMoveCapacity = 150;
    constexpr uint32_t kProofSimulationTolerance = 1024;
    constexpr uint32_t kRootSearchInitialNodeLimit = 256;
    constexpr uint32_t kRootSearchGeometricLimit = 4096;
    constexpr uint32_t kRootSearchArithmeticStep = 262144;
    constexpr uint32_t kInitialDominanceProofMax = 35;
    constexpr uint32_t kInitialDominanceDisproofMax = 110;
    constexpr uint32_t kDagFindThreshold = 64;
    constexpr uint32_t kOracleDagFindThreshold = 128;
    constexpr uint32_t kChildDagFindThreshold = 256;
    constexpr size_t kMaxDagTraceDepth = 1600;
    constexpr uint32_t kNoPromoteIgnoreProofThreshold = 100;
    constexpr uint32_t kNoPromoteIgnoreDisproofThreshold = 200;
    constexpr int kEnableGCDepth = 512;
    constexpr uint32_t kIgnoreUpwardProofThreshold = 100;
    constexpr uint32_t kIgnoreUpwardDisproofThreshold = 100;
    constexpr uint32_t kRootProofTolerance = 65536u * 1024u;
    constexpr uint32_t kRootDisproofTolerance = 65536u * 1024u;
    constexpr uint32_t kAdHocSumScale = 128;
    constexpr uint32_t kLongDropCount = 1;
    // OSL computes the growth limit from sizeof(HashKey)+sizeof(DfpnRecord)+2 pointers.
    // Keep the OSL layout size here; the ported record has different padding.
    constexpr uint64_t kOslmateHashGrowthUnitSize = 104;
    constexpr bool kEnableNagaiDagTest = true;
    constexpr bool kEnableFixedDepthShortcut = true;
    // OSL defines CHECKMATE_A3_SIMULLATION before the CHECKMATE_D2 branch.
    constexpr bool kEnableProofOracleAttackFixedDepthShortcut = true;
    constexpr bool kEnableKishimotoWidenThreshold = true;
    constexpr bool kEnableBlockingVerify = true;
    constexpr bool kEnableBlockingSimulation = true;
    constexpr bool kEnableGrandParentSimulation = true;

#if CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL
    template <typename T>
    using Optional = std::optional<T>;
    constexpr std::nullopt_t null_optional = std::nullopt;
#else
    struct NullOptional {};
    constexpr NullOptional null_optional{};

    template <typename T>
    class Optional {
    public:
        Optional() : has_value_(false), value_() {}
        Optional(NullOptional) : has_value_(false), value_() {}
        Optional(const T& value) : has_value_(true), value_(value) {}
        Optional(T&& value) : has_value_(true), value_(std::move(value)) {}

        Optional& operator=(NullOptional) {
            has_value_ = false;
            return *this;
        }

        Optional& operator=(const T& value) {
            value_ = value;
            has_value_ = true;
            return *this;
        }

        Optional& operator=(T&& value) {
            value_ = std::move(value);
            has_value_ = true;
            return *this;
        }

        void reset() { has_value_ = false; }

        explicit operator bool() const { return has_value_; }

        T& operator*() { return value_; }
        const T& operator*() const { return value_; }
        T* operator->() { return &value_; }
        const T* operator->() const { return &value_; }

    private:
        bool has_value_;
        T value_;
    };
#endif

    template <size_t Capacity>
    class FixedMoveVector {
    public:
        using iterator = Move*;

        bool empty() const { return size_ == 0; }
        size_t size() const { return size_; }

        iterator begin() { return moves_.data(); }
        iterator end() { return moves_.data() + size_; }

        Move& operator[](const size_t index) { return moves_[index]; }

        void push_back(const Move move) {
            assert(size_ < Capacity);
            moves_[size_++] = move;
        }

    private:
        std::array<Move, Capacity> moves_;
        size_t size_ = 0;
    };

    uint32_t next_root_search_limit(const uint32_t current, const uint32_t max_search_node) {
        if (current >= max_search_node) {
            return max_search_node;
        }
        uint64_t next = 0;
        if (current < kRootSearchGeometricLimit) {
            next = static_cast<uint64_t>(current) * 4;
        }
        else if (current < kRootSearchArithmeticStep) {
            next = static_cast<uint64_t>(current) * 2;
        }
        else {
            next = static_cast<uint64_t>(current) + kRootSearchArithmeticStep;
        }
        return static_cast<uint32_t>(std::min<uint64_t>(next, max_search_node));
    }

    struct OslHashKey128Layout {
        uint64_t board64;
        uint32_t board32;
        uint32_t piece_stand;
    };

    const std::array<std::array<OslHashKey128Layout, 32>, 256>& osl_hash_gen_table() {
        static const std::array<std::array<OslHashKey128Layout, 32>, 256> table = { {
#include "osl_hash.txt"
        } };
        return table;
    }

    int osl_square_index(const Square square) {
        if (!isInSquare(square)) {
            return 0; // Square::STAND()
        }
        return (static_cast<int>(makeFile(square)) + 1) * 16
            + (static_cast<int>(makeRank(square)) + 1) + 1;
    }

    int osl_ptype_index(const PieceType piece_type) {
        switch (piece_type) {
        case Pawn: return 10;
        case Lance: return 11;
        case Knight: return 12;
        case Silver: return 13;
        case Bishop: return 14;
        case Rook: return 15;
        case Gold: return 9;
        case King: return 8;
        case ProPawn: return 2;
        case ProLance: return 3;
        case ProKnight: return 4;
        case ProSilver: return 5;
        case Horse: return 6;
        case Dragon: return 7;
        default: return 0;
        }
    }

    int osl_ptypeo_index_for_hash(const Color color, const PieceType piece_type) {
        const int ptype = osl_ptype_index(piece_type);
        // OSL PtypeO index is ptypeO - PTYPEO_MIN.  BLACK ptypeO is ptype,
        // WHITE ptypeO is ptype - 16, and PTYPEO_MIN is -16.
        return color == Black ? ptype + 16 : ptype;
    }

    const OslHashKey128Layout& osl_hash_seed(const Square square, const Color color, const PieceType piece_type) {
        return osl_hash_gen_table()[static_cast<size_t>(osl_square_index(square))]
            [static_cast<size_t>(osl_ptypeo_index_for_hash(color, piece_type))];
    }

    const OslHashKey128Layout& osl_hash_seed_direct(const int square_index, const int ptypeo_index) {
        return osl_hash_gen_table()[static_cast<size_t>(square_index)][static_cast<size_t>(ptypeo_index)];
    }

    inline void osl_add_hash(uint64_t& board64, uint32_t& board32,
        const Square square, const Color color, const PieceType piece_type) {
        const OslHashKey128Layout& key = osl_hash_seed(square, color, piece_type);
        board64 += key.board64;
        board32 += key.board32;
    }

    inline void osl_sub_hash(uint64_t& board64, uint32_t& board32,
        const Square square, const Color color, const PieceType piece_type) {
        const OslHashKey128Layout& key = osl_hash_seed(square, color, piece_type);
        board64 -= key.board64;
        board32 -= key.board32;
    }

    inline void osl_add_hash_direct(uint64_t& board64, uint32_t& board32,
        const int square_index, const int ptypeo_index) {
        const OslHashKey128Layout& key = osl_hash_seed_direct(square_index, ptypeo_index);
        board64 += key.board64;
        board32 += key.board32;
    }

    inline void osl_sub_hash_direct(uint64_t& board64, uint32_t& board32,
        const int square_index, const int ptypeo_index) {
        const OslHashKey128Layout& key = osl_hash_seed_direct(square_index, ptypeo_index);
        board64 -= key.board64;
        board32 -= key.board32;
    }

    template <typename Callback>
    void for_each_osl_stand_piece(const Hand& hand, Callback&& callback) {
        static constexpr std::array<std::pair<HandPiece, PieceType>, 7> pieces = { {
            { HPawn, Pawn }, { HLance, Lance }, { HKnight, Knight }, { HSilver, Silver },
            { HGold, Gold }, { HBishop, Bishop }, { HRook, Rook }
        } };
        for (const auto& piece : pieces) {
            const HandPiece hand_piece = piece.first;
            const PieceType piece_type = piece.second;
            const int count = static_cast<int>(hand.numOf(hand_piece));
            for (int i = 0; i < count; ++i) {
                callback(piece_type);
            }
        }
    }

    struct OslmateBoardKey {
        Key board_key = 0;
        uint64_t board_secondary = 0;

        bool operator==(const OslmateBoardKey& other) const {
            // OSL HashKey::boardKey() is BoardKey96: (board64, board32).
            return board_key == other.board_key
                && board_secondary == other.board_secondary;
        }
    };

    OslmateBoardKey make_oslmate_board_key(const Position& pos) {
        uint64_t board64 = 0;
        uint32_t board32 = 0;
        for (int sq_value = 0; sq_value < static_cast<int>(SquareNum); ++sq_value) {
            const Square square = static_cast<Square>(sq_value);
            const Piece piece = pos.piece(square);
            if (piece == Empty) {
                continue;
            }
            osl_add_hash(board64, board32, square, pieceToColor(piece), pieceToPieceType(piece));
        }
        for_each_osl_stand_piece(pos.hand(Black), [&](const PieceType piece_type) {
            osl_add_hash(board64, board32, SquareNum, Black, piece_type);
        });
        for_each_osl_stand_piece(pos.hand(White), [&](const PieceType piece_type) {
            osl_add_hash(board64, board32, SquareNum, White, piece_type);
        });
        board64 &= ~uint64_t{ 1 };
        board64 |= (pos.turn() == Black ? 0ull : 1ull);
        return { static_cast<Key>(board64), board32 };
    }

    OslmateBoardKey board_keys_after_move(
        const uint64_t board_index_key,
        const uint64_t board_secondary_key,
        const Color mover,
        const Move move) {
        uint64_t board64 = board_index_key;
        uint32_t board32 = static_cast<uint32_t>(board_secondary_key);
        if (!move) {
            // OSL treats an invalid move as (1 << 8), not a pass.
            constexpr int kOslInvalidFromSquare = 1;
            constexpr int kOslInvalidToSquare = 0;
            constexpr int kOslBlackEmptyPtypeOIndex = 16;
            osl_sub_hash_direct(board64, board32, kOslInvalidFromSquare, kOslBlackEmptyPtypeOIndex);
            osl_add_hash_direct(board64, board32, kOslInvalidToSquare, kOslBlackEmptyPtypeOIndex);
            board64 ^= uint64_t{ 1 };
            return { static_cast<Key>(board64), static_cast<uint64_t>(board32) };
        }
        if (!move.isDrop()) {
            const PieceType old_type = move.pieceTypeFrom();
            const PieceType new_type = move.pieceTypeTo();
            if (move.isCapture()) {
                const PieceType captured = move.cap();
                osl_sub_hash(board64, board32, move.to(), oppositeColor(mover), captured);
                osl_add_hash(board64, board32, SquareNum, mover, unpromote_piece_type(captured));
            }
            osl_sub_hash(board64, board32, move.from(), mover, old_type);
            osl_add_hash(board64, board32, move.to(), mover, new_type);
        }
        else {
            const PieceType dropped = move.pieceTypeDropped();
            osl_sub_hash(board64, board32, SquareNum, mover, dropped);
            osl_add_hash(board64, board32, move.to(), mover, dropped);
        }
        board64 ^= uint64_t{ 1 };
        return { static_cast<Key>(board64), static_cast<uint64_t>(board32) };
    }

    OslmateBoardKey board_keys_before_move(const Key board_index, const uint64_t board_secondary,
        const Color mover, const Move move) {
        uint64_t board64 = board_index;
        uint32_t board32 = static_cast<uint32_t>(board_secondary);
        if (!move.isDrop()) {
            const PieceType old_type = move.pieceTypeFrom();
            const PieceType new_type = move.pieceTypeTo();
            if (move.isCapture()) {
                const PieceType captured = move.cap();
                osl_add_hash(board64, board32, move.to(), oppositeColor(mover), captured);
                osl_sub_hash(board64, board32, SquareNum, mover, unpromote_piece_type(captured));
            }
            osl_add_hash(board64, board32, move.from(), mover, old_type);
            osl_sub_hash(board64, board32, move.to(), mover, new_type);
        }
        else {
            const PieceType dropped = move.pieceTypeDropped();
            osl_add_hash(board64, board32, SquareNum, mover, dropped);
            osl_sub_hash(board64, board32, move.to(), mover, dropped);
        }
        board64 ^= uint64_t{ 1 };
        return { static_cast<Key>(board64), board32 };
    }

    struct OslmatePositionKey {
        OslmateBoardKey board_key;
        Hand black_stand = Hand(0);

        bool operator==(const OslmatePositionKey& other) const {
            return board_key == other.board_key
                && black_stand == other.black_stand;
        }

        bool operator!=(const OslmatePositionKey& other) const {
            return !(*this == other);
        }
    };

    struct OslmateBoardKeyHash {
        size_t operator()(const OslmateBoardKey& key) const {
            // OSL std::hash<BoardKey> returns BoardKey96::signature(), i.e. board32.
            return static_cast<size_t>(static_cast<uint32_t>(key.board_secondary));
        }
    };

    inline OslmateBoardKey make_oslmate_board_key(const Key board_index, const uint64_t board_secondary) {
        return { board_index, board_secondary };
    }

    struct Threshold {
        uint32_t proof;
        uint32_t disproof;
    };

    enum class ProofPiecesType : int8_t {
        Unset = 0,
        Proof,
        Disproof,
    };

    struct PathRecord;
    class OslPieceNumberState;

    struct ChildState {
        ChildState() noexcept {}

        void reset_for_move(const Move move_) {
            move = move_;
            path_record = nullptr;
            proof_cost = 0;
        }

        Move move;
        ProofDisproof pdp;
        Move best_reply;
        Move last_move;
        Hand proof_pieces;
        uint32_t proof_plies;
        ProofPiecesType proof_pieces_type;
        uint32_t node_count;
        uint32_t min_pdp;
        uint64_t solved;
        uint64_t dag_moves;
        Hand proof_pieces_candidate;
        Square last_to;
        bool false_branch;
        bool dag_terminal;
        int8_t proof_cost;
        uint8_t need_full_width;
        Key board_index;
        uint64_t board_secondary;
        std::array<Hand, ColorNum> stands;
        const PathRecord* path_record;
    };

    struct King8RuntimeInfo {
        uint8_t drop_candidate = 0;
        uint8_t liberty = 0;
        uint8_t liberty_candidate = 0;
        uint8_t move_candidate_mask = 0;
        uint8_t liberty_count = 0;
        uint8_t edge_liberty = 0;

        uint16_t liberty_drop_mask() const {
            return static_cast<uint16_t>(drop_candidate) | (static_cast<uint16_t>(liberty) << 8);
        }
    };

    struct LibertyEstimate {
        uint8_t liberty = 0;
        bool has_effect = false;
    };

    constexpr std::array<PieceType, 7> kStandPieceTypes = {
        Gold, Pawn, Lance, Knight, Silver, Bishop, Rook
    };

    struct ProofNumberRuntimeTables {
        std::array<std::array<uint8_t, 8>, 0x10000> drop_liberty{};
        std::array<std::array<uint8_t, 0x100>, 0x100> pmajor_liberty{};
        std::array<std::array<uint8_t, 0x100>, 0x100> promote_liberty{};
        std::array<std::array<uint8_t, 0x100>, 0x100> other_move_liberty{};

        ProofNumberRuntimeTables();
    };
    const ProofNumberRuntimeTables& proof_number_runtime_tables();
    uint8_t stand_piece_mask(const Position& pos, Color attack_color);

    bool is_osl_normal_move(Move move);
    Move immediate_mate_move_in_1_osl(Position& pos, const OslPieceNumberState* current_piece_numbers = nullptr);
    Hand proof_pieces_leaf(const Position& pos, const Color attack_color, const Hand& max);
    Hand fixed_attack_leaf_proof_pieces(Move best_move);
    template <class MoveContainer>
    void reorder_osl_numbered_escape_target_moves(
        const OslPieceNumberState* current_piece_numbers,
        MoveContainer& moves);
    bool unpromoted_piece_has_effect_to_king(const Position& pos, Move move, Color attacker);
    Hand hand_max(const Hand& lhs, const Hand& rhs);
    void add_monopolized_pieces(const Hand& them, const Hand& max, Hand& out);
    bool has_unblockable_effect_to_king(PieceType piece_type, Color attack_color, Square from, Square king);
    Optional<Square> offset_square(Square sq, int file_delta, int rank_delta);
    int orient_for_attacker(Color attacker, int delta);
    Bitboard pinned_pieces_of(const Position& pos, Color pinned_color);
    Optional<Square> king8_square(Square king, int dir_index, Color attack_color);
    King8RuntimeInfo king8_runtime_info_at(const Position& pos, Color attack_color);
    ProofDisproof fixed_attack_estimation_zero(const Position& pos, const Color attack_color);
    bool immediate_can_checkmate_drop_ptype(PieceType piece_type, int dir_index, uint8_t liberty_mask);
    bool immediate_slow_drop_ok(const Position& pos, Color attack_color,
        Square target_king, Square drop, PieceType piece_type, int dir_index, const King8RuntimeInfo& king8_info);
    Move immediate_mate_move_by_osl_move_candidates(Position& pos, Color attack_color,
        Square target_king, const King8RuntimeInfo& king8_info,
        const OslPieceNumberState* current_piece_numbers);
    inline Bitboard effect_set_at(const Position& pos, const Color c, const Square sq);
    inline bool effect_has_at(const Position& pos, const Color c, const Square sq);
    inline int effect_count(const Position& pos, const Color c, const Square sq);
    inline bool has_multiple_effect_at(const Position& pos, Color c, Square sq);

    uint64_t osl_system_memory_use_limit() {
#ifdef _WIN32
        MEMORYSTATUSEX statex{};
        statex.dwLength = sizeof(statex);
        if (GlobalMemoryStatusEx(&statex)) {
            return static_cast<uint64_t>(statex.ullTotalPhys);
        }
        return 0;
#else
        std::ifstream is("/proc/meminfo");
        std::string name;
        uint64_t value = 0;
        std::string unit;
        if (is >> name >> value >> unit && name == "MemTotal:" && unit == "kB") {
            return value * 1024ull;
        }
        return 0;
#endif
    }

    uint64_t osl_resident_memory_use() {
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS pmc{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
            return static_cast<uint64_t>(pmc.WorkingSetSize);
        }
        return 0;
#else
        std::ifstream is("/proc/self/statm");
        uint64_t total = 0;
        uint64_t resident = 0;
        if (is >> total >> resident) {
            return resident * 4096ull;
        }
        return 0;
#endif
    }

    double osl_memory_use_ratio() {
        static const uint64_t memory_limit = osl_system_memory_use_limit();
        if (memory_limit == 0) {
            return 0.0;
        }
        return static_cast<double>(osl_resident_memory_use()) / static_cast<double>(memory_limit);
    }

    ProofDisproof fixed_escape_by_move_zero(Position& pos, const Color attack_color, Move& best_move,
        Hand& proof_pieces, const OslPieceNumberState* current_piece_numbers) {
        const Square target_king = pos.kingSquare(oppositeColor(attack_color));
        if (isInSquare(target_king) && effect_has_at(pos, attack_color, target_king)) {
            best_move = Move::moveNone();
            proof_pieces = Hand(0);
            return ProofDisproof::NoEscape();
        }
        if (const Move mate1 = immediate_mate_move_in_1_osl(pos, current_piece_numbers)) {
            best_move = mate1;
            proof_pieces = fixed_attack_leaf_proof_pieces(mate1);
            return ProofDisproof::Checkmate();
        }
        return fixed_attack_estimation_zero(pos, attack_color);
    }

    // 王手と応手の生成で省略された不成の手を復元する。
    Move ignored_unpromoted_move(const Move promoted, const Color mover) {
        if (promoted.isDrop() || !promoted.isPromotion()) {
            return Move::moveNone();
        }
        const Rank rank = makeRank(promoted.to());
        switch (promoted.pieceTypeFrom()) {
        case Pawn:
            if (rank == (mover == Black ? Rank1 : Rank9)) {
                return Move::moveNone();
            }
            break;
        case Lance:
            if (rank != (mover == Black ? Rank2 : Rank8)) {
                return Move::moveNone();
            }
            break;
        case Bishop:
        case Rook:
            break;
        default:
            return Move::moveNone();
        }
        return Move(promoted.value() & ~Move::PromoteFlag);
    }

    template <class MoveContainer>
    bool append_unpromoted_escapes(MoveContainer& moves, const Color defender) {
        const size_t original_size = moves.size();
        for (size_t i = 0; i < original_size; ++i) {
            if (const Move unpromoted = ignored_unpromoted_move(moves[i], defender)) {
                moves.push_back(unpromoted);
            }
        }
        return moves.size() != original_size;
    }

    bool fixed_defense_is_mated(Position& pos, const Color attack_color,
        Hand* proof_pieces, const Move last_attack_move,
        const OslPieceNumberState* current_piece_numbers) {
        const Color defense_color = oppositeColor(attack_color);
        const Square attacker_king = pos.kingSquare(attack_color);
        if (isInSquare(attacker_king) && effect_has_at(pos, defense_color, attacker_king)) {
            return false;
        }

        std::array<ExtMove, kMoveBufferSize> buffer;
        const ExtMove* last = generateOslmateEscapeNonblockMoves(buffer.data(), pos);
        const int nonblock_moves = static_cast<int>(last - buffer.data());
        // 玉以外で王手駒を取る手は玉の移動より先に生成される。
        if (nonblock_moves > 3 && buffer[0].move.pieceTypeFrom() != King) {
            return false;
        }
        const bool cut_candidate =
            nonblock_moves - ((pos.hand(attack_color).exists<HGold>() || pos.hand(attack_color).exists<HSilver>()) ? 1 : 0) > 4;
        if (cut_candidate) {
            return false;
        }

        FixedMoveVector<kCheckOrEscapeMoveCapacity> moves;
        FixedMoveVector<kCheckOrEscapeMoveCapacity> blocking_moves;
        size_t pending_count = 0;

        const Square defense_king = pos.kingSquare(defense_color);
        const Bitboard checkers = pos.checkersBB();
        const Square checker = checkers.popCount() == 1 ? checkers.constFirstOneFromSQ11() : SquareNum;
        const bool blockable_check = checker != SquareNum
            && !has_unblockable_effect_to_king(pieceToPieceType(pos.piece(checker)), attack_color, checker, defense_king);

        for (const ExtMove* it = buffer.data(); it != last; ++it) {
            moves.push_back(it->move);
        }
        reorder_osl_numbered_escape_target_moves(current_piece_numbers, moves);

        const auto collect_blocking_moves = [&]() {
            const ExtMove* block_last = generateOslmateEscapeBlockMoves(buffer.data(), pos);
            for (const ExtMove* it = buffer.data(); it != block_last; ++it) {
                blocking_moves.push_back(it->move);
            }
            reorder_osl_numbered_escape_target_moves(current_piece_numbers, blocking_moves);
        };

        if (moves.empty() && blockable_check) {
            collect_blocking_moves();
            // 先に読む合駒を moves に移し、残りだけを元の順序で先頭に詰める。
            for (const Move move : blocking_moves) {
                const bool priority = move.isDrop()
                    ? effect_has_at(pos, defense_color, move.to())
                    : kingAttack(defense_king).isSet(move.from())
                        || has_multiple_effect_at(pos, defense_color, move.to());
                if (priority) {
                    moves.push_back(move);
                }
                else {
                    blocking_moves[pending_count++] = move;
                }
            }
        }
        if (moves.empty() && pending_count == 0) {
            if (!blockable_check && last_attack_move && last_attack_move.isDrop()
                && last_attack_move.pieceTypeDropped() == Pawn) {
                return false;
            }
            if (proof_pieces) {
                *proof_pieces = proof_pieces_leaf(pos, attack_color, pos.hand(attack_color));
            }
            return true;
        }

        const CheckInfo ci(pos);
        Hand aggregate(0);
        size_t move_index = 0;
        bool added_blocking_moves = false;
        bool added_unpromoted_moves = false;
        while (true) {
            while (move_index < moves.size()) {
                const Move move = moves[move_index++];
                StateInfo st;
                pos.doMove(move, st, ci, pos.moveGivesCheck(move, ci));

                const Move mate = immediate_mate_move_in_1_osl(pos, current_piece_numbers);
                pos.undoMove(move);
                if (!mate) {
                    return false;
                }
                if (proof_pieces) {
                    aggregate = hand_max(aggregate, fixed_attack_leaf_proof_pieces(mate));
                }
            }

            if (!added_blocking_moves && blockable_check) {
                added_blocking_moves = true;
                if (nonblock_moves != 0) {
                    collect_blocking_moves();
                    pending_count = blocking_moves.size();
                }
                for (size_t i = 0; i < pending_count; ++i) {
                    moves.push_back(blocking_moves[i]);
                }
                if (move_index < moves.size()) {
                    continue;
                }
            }

            if (added_unpromoted_moves || !append_unpromoted_escapes(moves, defense_color)) {
                break;
            }
            added_unpromoted_moves = true;
        }

        if (proof_pieces) {
            *proof_pieces = aggregate;
            if (blockable_check) {
                add_monopolized_pieces(pos.hand(defense_color), pos.hand(attack_color), *proof_pieces);
            }
        }
        return true;
    }

    bool immediate_knight_blocking_vertical_attack(const Position& pos, const Color attack_color, Square sq) {
        const auto up = offset_square(sq, 0, orient_for_attacker(attack_color, -1));
        if (!up) {
            return false;
        }

        const Bitboard effect_at_up = effect_set_at(pos, attack_color, *up);
        const Bitboard sliders = effect_at_up & pos.bbOf(Lance, Rook, Dragon);
        if (!sliders.andIsAny(lanceAttackToEdge(oppositeColor(attack_color), sq))) {
            return false;
        }

        Square scan = *up;
        for (int i = 0; i < 3; ++i) {
            const Piece piece = pos.piece(scan);
            const bool can_move_on_by_defender = piece == Empty || pieceToColor(piece) == attack_color;
            if (!can_move_on_by_defender) {
                return false;
            }
            if (effect_count(pos, attack_color, scan) == 1) {
                return true;
            }
            if (piece != Empty) {
                return false;
            }
            const auto next = offset_square(scan, 0, orient_for_attacker(attack_color, -1));
            if (!next) {
                return false;
            }
            scan = *next;
        }
        return false;
    }
    bool immediate_knight_blocking_diagonal_attack(const Position& pos, const Color attack_color,
        const Square target_king, const King8RuntimeInfo& king8_info, const Square sq) {
        const auto up = king8_square(target_king, 1, attack_color);
        if (!up) {
            return false;
        }
        if ((king8_info.liberty_candidate & (1u << 1)) == 0) {
            return false;
        }

        const Bitboard effect_at_up = effect_set_at(pos, attack_color, *up);
        Bitboard bishops = effect_at_up & pos.bbOf(Bishop, Horse);
        while (bishops.isAny()) {
            const Square from = bishops.firstOneFromSQ11();
            if (!betweenBB(from, *up).isSet(sq)) {
                continue;
            }
            if (effect_at_up.popCount() == 1) {
                return true;
            }
            const Piece up_piece = pos.piece(*up);
            if (up_piece != Empty) {
                return false;
            }
            const auto behind = offset_square(*up,
                static_cast<int>(makeFile(*up)) - static_cast<int>(makeFile(sq)),
                static_cast<int>(makeRank(*up)) - static_cast<int>(makeRank(sq)));
            if (!behind) {
                continue;
            }
            const Piece behind_piece = pos.piece(*behind);
            if ((behind_piece == Empty || pieceToColor(behind_piece) == attack_color)
                && effect_count(pos, attack_color, *behind) == 1) {
                return true;
            }
        }
        return false;
    }

    Move immediate_mate_move_by_osl_knight_candidates(Position& pos, const Color attack_color,
        const Square target_king, const King8RuntimeInfo& king8_info) {
        if (king8_info.liberty != 0) {
            return Move::moveNone();
        }

        const bool can_drop_knight = pos.hand(attack_color).exists<HKnight>() != 0;
        const Bitboard knights = pos.bbOf(Knight, attack_color);
        if (!can_drop_knight && !knights.isAny()) {
            return Move::moveNone();
        }
        const Color defense_color = oppositeColor(attack_color);
        static constexpr std::array<std::pair<int, int>, 2> kOslKnightOrder = { {
            { 1, 2 }, { -1, 2 }
        } };

        for (const auto& delta : kOslKnightOrder) {
            const int file_delta = delta.first;
            const int rank_delta = delta.second;
            const auto to = offset_square(
                target_king,
                orient_for_attacker(attack_color, file_delta),
                orient_for_attacker(attack_color, rank_delta));
            if (!to) {
                continue;
            }
            const Piece target_piece = pos.piece(*to);
            if (target_piece != Empty && pieceToColor(target_piece) == attack_color) {
                continue;
            }
            Bitboard knight_attackers = knightAttack(defense_color, *to) & knights;
            if (knight_attackers.isAny()) {
                knight_attackers &= ~pinned_pieces_of(pos, attack_color);
            }
            if (!knight_attackers.isAny() && !(can_drop_knight && target_piece == Empty)) {
                continue;
            }
            const Bitboard defense_effect = effect_set_at(pos, defense_color, *to);
            if (defense_effect.isAny() && (defense_effect & ~pinned_pieces_of(pos, defense_color)).isAny()) {
                continue;
            }
            if (immediate_knight_blocking_vertical_attack(pos, attack_color, *to)
                || immediate_knight_blocking_diagonal_attack(pos, attack_color, target_king, king8_info, *to)) {
                continue;
            }
            return knight_attackers.isAny()
                ? makeCaptureMove(Knight, knight_attackers.firstOneFromSQ11(), *to, pos)
                : makeDropMove(Knight, *to);
        }

        return Move::moveNone();
    }

    Move immediate_mate_move_by_osl_drop_candidates(Position& pos, const Color attack_color,
        const Square target_king, const King8RuntimeInfo& king8_info) {
        if (!king8_info.drop_candidate) {
            return Move::moveNone();
        }
        // kStandPieceTypes の順を維持し、打ち歩詰めと専用判定の桂打ちを除く。
        static constexpr std::array<PieceType, 5> drop_types = { Gold, Lance, Silver, Bishop, Rook };
        static const auto drop_directions = [] {
            std::array<std::array<uint8_t, drop_types.size()>, 256> masks{};
            for (size_t liberty = 0; liberty < masks.size(); ++liberty) {
                for (size_t i = 0; i < drop_types.size(); ++i) {
                    for (int dir = 0; dir < 8; ++dir) {
                        if (immediate_can_checkmate_drop_ptype(drop_types[i], dir, static_cast<uint8_t>(liberty))) {
                            masks[liberty][i] |= static_cast<uint8_t>(1u << dir);
                        }
                    }
                }
            }
            return masks;
        }();

        // 逃げ道をすべて塞げる方向に絞り、長い利きの遮断は実際の盤面で確認する。
        const auto& directions = drop_directions[king8_info.liberty];
        for (size_t i = 0; i < drop_types.size(); ++i) {
            const PieceType piece_type = drop_types[i];
            unsigned bits = directions[i] & king8_info.drop_candidate;
            if (!bits || !pos.hand(attack_color).exists(pieceTypeToHandPiece(piece_type))) {
                continue;
            }
            for (; bits; bits &= bits - 1) {
                const int dir_index = firstOneFromLSB(bits);
                const auto to = king8_square(target_king, dir_index, attack_color);
                if (to && immediate_slow_drop_ok(pos, attack_color, target_king, *to, piece_type, dir_index, king8_info)) {
                    return makeDropMove(piece_type, *to);
                }
            }
        }

        return Move::moveNone();
    }

    Move immediate_mate_move_in_1_osl(Position& pos, const OslPieceNumberState* current_piece_numbers) {
        if (pos.inCheck()) {
            return Move::moveNone();
        }

        const Color attack_color = pos.turn();
        const Square target_king = pos.kingSquare(oppositeColor(attack_color));
        const King8RuntimeInfo king8_info = king8_runtime_info_at(pos, attack_color);
        if (const Move move = immediate_mate_move_by_osl_move_candidates(
            pos, attack_color, target_king, king8_info, current_piece_numbers)) {
            return move;
        }

        if (const Move move = immediate_mate_move_by_osl_knight_candidates(
            pos, attack_color, target_king, king8_info)) {
            return move;
        }

        return immediate_mate_move_by_osl_drop_candidates(
            pos, attack_color, target_king, king8_info);
    }
    std::array<Hand, ColorNum> stand_pair(const Position& pos) {
        return { pos.hand(Black), pos.hand(White) };
    }

    std::array<Hand, ColorNum> stand_pair_after_move(const std::array<Hand, ColorNum>& stands,
        const Color mover, const Move move) {
        std::array<Hand, ColorNum> next = stands;
        if (move.isDrop()) {
            next[mover].minusOne(move.handPieceDropped());
            return next;
        }
        if (move.isCapture()) {
            const PieceType captured = move.cap();
            next[mover].plusOne(pieceTypeToHandPiece(unpromote_piece_type(captured)));
        }
        return next;
    }

    struct OracleState {
        Key board_index = 0;
        uint64_t board_secondary = 0;
        std::array<Hand, ColorNum> stands{ Hand(0), Hand(0) };
    };

    bool osl_stand_is_superior_or_equal(const Hand& lhs, const Hand& rhs) {
        // Hand も駒種間に桁借り用のビットを持つため、OSL の並びへの変換は不要。
        return lhs.isEqualOrSuperior(rhs);
    }

    OracleState oracle_state_after_move(const OracleState& oracle, const Color mover, const Move move) {
        OracleState next;
        const auto keys = board_keys_after_move(oracle.board_index, oracle.board_secondary, mover, move);
        next.board_index = keys.board_key;
        next.board_secondary = keys.board_secondary;
        next.stands = stand_pair_after_move(oracle.stands, mover, move);
        return next;
    }

    OracleState oracle_state_from_current_node(const Key board_index, const uint64_t board_secondary,
        const std::array<Hand, ColorNum>& stands) {
        OracleState oracle;
        oracle.board_index = board_index;
        oracle.board_secondary = board_secondary;
        oracle.stands = stands;
        return oracle;
    }

    OracleState oracle_state_before_move(const Key board_index, const uint64_t board_secondary,
        const std::array<Hand, ColorNum>& stands, const Move move, const Color mover) {
        OracleState prev;
        const auto keys = board_keys_before_move(board_index, board_secondary, mover, move);
        prev.board_index = keys.board_key;
        prev.board_secondary = keys.board_secondary;
        prev.stands = stands;
        if (move.isDrop()) {
            prev.stands[mover].plusOne(move.handPieceDropped());
            return prev;
        }
        if (move.isCapture()) {
            const PieceType captured = move.cap();
            prev.stands[mover].minusOne(pieceTypeToHandPiece(unpromote_piece_type(captured)));
        }
        return prev;
    }

    Hand hand_max(const Hand& lhs, const Hand& rhs) {
        Hand result(0);
        for (const HandPiece hp : { HPawn, HLance, HKnight, HSilver, HGold, HBishop, HRook }) {
            result.orEqual(static_cast<int>(std::max(lhs.numOf(hp), rhs.numOf(hp))), hp);
        }
        return result;
    }

    void add_monopolized_pieces(const Hand& them, const Hand& max, Hand& out) {
        out.setPP(max, them);
    }

    bool is_unblockable_check(const Position& pos) {
        const Square king = pos.kingSquare(pos.turn());
        Bitboard checkers = pos.checkersBB();
        const int checker_count = checkers.popCount();
        if (checker_count != 1) {
            return checker_count > 1;
        }
        const Square from = checkers.firstOneFromSQ11();
        const Color attack_color = oppositeColor(pos.turn());
        const PieceType attacker_type = pieceToPieceType(pos.piece(from));
        return has_unblockable_effect_to_king(attacker_type, attack_color, from, king);
    }

    Hand proof_pieces_leaf(const Position& pos, const Color attack_color, const Hand& max) {
        Hand result(0);
        if (!is_unblockable_check(pos)) {
            add_monopolized_pieces(pos.hand(oppositeColor(attack_color)), max, result);
        }
        return result;
    }

    Hand fixed_attack_leaf_proof_pieces(const Move best_move) {
        Hand result(0);
        if (best_move.isDrop()) {
            result.plusOne(best_move.handPieceDropped());
        }
        return result;
    }

    Hand disproof_pieces_leaf(const Position& pos, const Color attack_color, const Hand& max) {
        Hand result(0);
        add_monopolized_pieces(pos.hand(attack_color), max, result);
        return result;
    }

    // 子局面の証明駒・反証駒を、着手前の持ち駒に戻す。
    Hand required_pieces_before_move(const Hand& child_pieces, const Move move, const Hand& max) {
        Hand result = child_pieces;
        if (move.isDrop()) {
            const HandPiece hp = move.handPieceDropped();
            if (result.numOf(hp) < max.numOf(hp)) {
                result.plusOne(hp);
            }
        }
        else if (move.isCapture()) {
            const HandPiece hp = pieceTypeToHandPiece(unpromote_piece_type(move.cap()));
            if (result.exists(hp)) {
                result.minusOne(hp);
            }
        }
        return result;
    }

    Move complete_move_for_position(const Position& pos, Move move) {
        if (!move || move.isDrop()) {
            return move;
        }
        PieceType from_type = move.pieceTypeFrom();
        if (from_type == Empty) {
            from_type = pieceToPieceType(pos.piece(move.from()));
        }
        Move result = pieceToPieceType(pos.piece(move.to())) == Empty
            ? makeMove(from_type, move.from(), move.to())
            : makeCaptureMove(from_type, move.from(), move.to(), pos);
        if (move.isPromotion() && (from_type & PTPromote) == 0) {
            result |= promoteFlag();
        }
        return result;
    }

    PieceType osl_move_ptype(const Position& pos, Move move) {
        if (!move) {
            return Occupied;
        }
        if (move.isDrop()) {
            return move.pieceTypeDropped();
        }

        const PieceType board_from_type = pieceToPieceType(pos.piece(move.from()));
        const PieceType from_type = board_from_type == Empty ? move.pieceTypeFrom() : board_from_type;
        return move.pieceTypeTo(from_type);
    }

    bool grand_parent_simulation_suitable(const std::vector<Move>& move_history) {
        if (move_history.size() < 3) {
            return false;
        }

        const Move alm = move_history[move_history.size() - 1];
        const Move dlm = move_history[move_history.size() - 2];
        const Move alm2 = move_history[move_history.size() - 3];
        return is_osl_normal_move(dlm)
            && alm.to() == dlm.to()
            && !dlm.isCapture()
            && is_osl_normal_move(alm2)
            && alm2.to() == alm.from();
    }

    bool is_delay_escape_node(const Position& pos, const Square last_to) {
        const Color defense_color = pos.turn();
        const Color attack_color = oppositeColor(defense_color);
        if (last_to == SquareNum) {
            return false;
        }
        const Bitboard defense_effect = effect_set_at(pos, defense_color, last_to);
        const Bitboard defense_attackers_except_king =
            defense_effect & ~pos.bbOf(King, defense_color);
        return defense_effect.isAny()
            && (defense_attackers_except_king.isAny()
                || !effect_has_at(pos, attack_color, last_to));
    }

    class PathEncodingTable {
    public:
        static constexpr size_t MaxEncodingLength = 256;
        static constexpr size_t SquareCapacity = 0x100;
        static constexpr size_t PtypeCapacity = 16;

        PathEncodingTable() {
            std::mt19937 mt_random;
            for (size_t depth = 0; depth < MaxEncodingLength; ++depth) {
                for (size_t square = 0; square < SquareCapacity; ++square) {
                    for (size_t piece_type = 0; piece_type < PtypeCapacity; ++piece_type) {
                        const uint64_t high = mt_random();
                        const uint32_t low = mt_random();
                        values_[depth][square][piece_type] = (high << 32) + (low & ~UINT32_C(1));
                    }
                }
            }
        }

        uint64_t get(const size_t depth, const int pos, const int ptype) const {
            assert(0 <= pos && pos < static_cast<int>(SquareCapacity));
            assert(0 <= ptype && ptype < static_cast<int>(PtypeCapacity));
            return values_[depth % MaxEncodingLength][static_cast<size_t>(pos)][static_cast<size_t>(ptype)];
        }

        uint64_t get(const size_t depth, const Move move) const {
            const int from = move.isDrop() ? 0 : osl_square_index(move.from());
            const int to = osl_square_index(move.to());
            const int from_piece = osl_ptype_index(move.pieceTypeFromOrDropped());
            const int to_piece = osl_ptype_index(move.pieceTypeTo());
            return get(depth, from, from_piece) + get(depth, to, to_piece) + 1;
        }

        static const PathEncodingTable& instance() {
            static const PathEncodingTable table;
            return table;
        }

    private:
        std::array<std::array<std::array<uint64_t, PtypeCapacity>, SquareCapacity>, MaxEncodingLength> values_{};
    };

    class PathEncoding {
    public:
        explicit PathEncoding(const Color turn) : path_(turn == Black ? 0 : 1) {}

        void pushMove(const Move move) {
            path_ += PathEncodingTable::instance().get(static_cast<size_t>(depth_), move);
            ++depth_;
        }

        bool operator==(const PathEncoding& other) const { return path_ == other.path_; }

    private:
        uint64_t path_ = 0;
        int depth_ = 0;
    };

    struct DfpnRecord {
        ProofDisproof proof_disproof = ProofDisproof::Unknown();
        Move best_move = Move::moveNone();
        std::array<Hand, ColorNum> stands{ Hand(0), Hand(0) };
        Hand proof_pieces = Hand(0);
        Hand proof_pieces_candidate = Hand(0);
        // 詰みの証明に必要な手数の上界。受け方では解決済みの応手の最大値を保持する。
        uint32_t proof_plies = 0;
        uint64_t solved = 0;
        uint64_t dag_moves = 0;
        uint32_t node_count = 0;
        uint32_t min_pdp = ProofDisproof::PROOF_MAX;
        Move last_move = Move::moveNone();
        Square last_to = SquareNum;
        ProofPiecesType proof_pieces_set = ProofPiecesType::Unset;
        uint8_t need_full_width = 0;
        bool false_branch = false;
        bool dag_terminal = false;

        DfpnRecord() = default;
        explicit DfpnRecord(const Position& pos) : stands(stand_pair(pos)) {}
        explicit DfpnRecord(const std::array<Hand, ColorNum>& current_stands) : stands(current_stands) {}

        void setFrom(const DfpnRecord& src) {
            proof_disproof = src.proof_disproof;
            best_move = src.best_move;
            proof_pieces = src.proof_pieces;
            proof_pieces_candidate = src.proof_pieces_candidate;
            proof_plies = src.proof_plies;
            node_count = 1;
            min_pdp = src.min_pdp;
            last_move = Move::moveNone();
            last_to = SquareNum;
            proof_pieces_set = src.proof_pieces_set;
            solved = 0;
            dag_moves = 0;
            need_full_width = 0;
            false_branch = false;
            dag_terminal = false;
        }

        uint32_t proof() const { return proof_disproof.proof; }
        uint32_t disproof() const { return proof_disproof.disproof; }

        void setProofPieces(const Hand& hand) {
            assert(proof_pieces_set == ProofPiecesType::Unset);
            proof_pieces_set = ProofPiecesType::Proof;
            proof_pieces = hand;
        }

        void setDisproofPieces(const Hand& hand) {
            assert(proof_pieces_set == ProofPiecesType::Unset);
            proof_pieces_set = ProofPiecesType::Disproof;
            proof_pieces = hand;
        }

        const Hand& proofPieces() const {
            assert(proof_pieces_set == ProofPiecesType::Proof);
            return proof_pieces;
        }

        const Hand& disproofPieces() const {
            assert(proof_pieces_set == ProofPiecesType::Disproof);
            return proof_pieces;
        }
    };

    void copy_record_to_child(ChildState& child, const DfpnRecord& record) {
        child.pdp = record.proof_disproof;
        child.best_reply = record.best_move;
        child.last_move = record.last_move;
        child.proof_pieces_type = record.proof_pieces_set;
        child.proof_pieces = record.proof_pieces;
        child.proof_plies = record.proof_plies;
        child.node_count = record.node_count;
        child.proof_pieces_candidate = record.proof_pieces_candidate;
        child.solved = record.solved;
        child.dag_moves = record.dag_moves;
        child.min_pdp = record.min_pdp;
        child.last_to = record.last_to;
        child.need_full_width = record.need_full_width;
        child.false_branch = record.false_branch;
        child.dag_terminal = record.dag_terminal;
    }

    void copy_child_to_record(DfpnRecord& record, const ChildState& child) {
        record.proof_disproof = child.pdp;
        record.best_move = child.best_reply;
        record.last_move = child.last_move;
        record.proof_pieces_set = child.proof_pieces_type;
        record.proof_pieces = child.proof_pieces;
        record.proof_plies = child.proof_plies;
        record.node_count = child.node_count;
        record.proof_pieces_candidate = child.proof_pieces_candidate;
        record.solved = child.solved;
        record.dag_moves = child.dag_moves;
        record.min_pdp = child.min_pdp;
        record.last_to = child.last_to;
        record.need_full_width = child.need_full_width;
        record.false_branch = child.false_branch;
        record.dag_terminal = child.dag_terminal;
    }

    bool is_osl_normal_move(const Move move) {
        return move.isAny() && move.isOK();
    }

    inline uint32_t saturate_sum(const uint64_t value, const uint32_t limit) {
        return static_cast<uint32_t>(std::min<uint64_t>(value, limit));
    }

    inline void accumulate_record_node_count(DfpnRecord& record, const uint64_t node_count_org, const uint64_t current_node_count) {
        if (current_node_count <= node_count_org) {
            return;
        }
        record.node_count = saturate_sum(
            static_cast<uint64_t>(record.node_count) + (current_node_count - node_count_org),
            std::numeric_limits<uint32_t>::max());
    }

    struct PathRecord {
        static constexpr int MaxDistance = 1024 * 128;

        int distance = MaxDistance;
        bool visiting = false;
        uint32_t node_count = 0;
        std::forward_list<PathEncoding> twin_paths;

        bool hasTwin(const PathEncoding& path) const {
            return std::find(twin_paths.begin(), twin_paths.end(), path) != twin_paths.end();
        }

        void addTwin(const PathEncoding& path) {
            twin_paths.push_front(path);
        }
    };

    inline void set_path_node_count(PathRecord* path_record, const uint32_t node_count) {
        if (path_record) {
            path_record->node_count = node_count;
        }
    }

    struct DepthLimitReached {};

    // 置換表と経路表は探索ごとに大量の小さいノードを確保・解放する。
    // プールを各表に持たせ、表を破棄するまでアロケータを有効に保つ。
    template <typename Record>
    struct RecordTable {
#if CSHOGI_OSL_DFPN_HAS_PMR
        // MSVC で巨大なバケット配列まで複数個まとめて確保されるのを防ぐ。
        std::pmr::unsynchronized_pool_resource pool{ std::pmr::pool_options{ 0, 256 } };
        std::pmr::unordered_map<OslmateBoardKey, std::pmr::forward_list<Record>, OslmateBoardKeyHash> table_{ &pool };
#else
        std::unordered_map<OslmateBoardKey, std::forward_list<Record>, OslmateBoardKeyHash> table_;
#endif
    };

    class DfpnTable : private RecordTable<DfpnRecord> {
    public:
        void reset_for_new_search(const size_t growth_limit) {
            table_.clear();
            total_size_ = 0;
            gc_threshold_ = 10;
            growth_limit_ = std::max<size_t>(1024, growth_limit);
            table_.reserve(growth_limit_ + growth_limit_ / 128 + 1);
        }

        size_t growth_limit() const { return growth_limit_; }

        static bool same_stands(const DfpnRecord& record, const std::array<Hand, ColorNum>& stands) {
            return record.stands[Black] == stands[Black];
        }

        DfpnRecord probe(const Position& pos, const Color attack_color) const {
            return probe(make_oslmate_board_key(pos), stand_pair(pos), attack_color);
        }

        DfpnRecord probe(const OslmateBoardKey& keys, const std::array<Hand, ColorNum>& stands,
            const Color attack_color, const int64_t remaining = INT_MAX) const {
            DfpnRecord result(stands);
            const auto it = table_.find(keys);
            if (it == table_.end()) {
                return result;
            }

            const Hand attack_stand = stands[attack_color];
            const Hand defense_stand = stands[oppositeColor(attack_color)];
            uint32_t proof_hint = 1;
            uint32_t disproof_hint = 1;

            for (const DfpnRecord& record : it->second) {
                // 同一局面でも別の手順で深く到達すると、詰みや一部の応手の証明が
                // 手数上限に収まらない。持ち駒の優越による再利用にも同じ制約を課す。
                if (record.proof_plies > remaining && !record.proof_disproof.isCheckmateFail()) {
                    continue;
                }
                const bool same = same_stands(record, stands);
                if (same) {
                    result = record;
                    if (result.proof_disproof.isFinal()) {
                        break;
                    }
                    continue;
                }
                if (record.proof_disproof.isCheckmateSuccess()) {
                    if (osl_stand_is_superior_or_equal(attack_stand, record.proofPieces())) {
                        result.setFrom(record);
                        break;
                    }
                }
                else if (record.proof_disproof.isCheckmateFail()) {
                    if (osl_stand_is_superior_or_equal(defense_stand, record.disproofPieces())) {
                        result.setFrom(record);
                        break;
                    }
                }
                if (record.proof_disproof.isFinal()) {
                    continue;
                }
                const Hand record_attack = record.stands[attack_color];
                if (osl_stand_is_superior_or_equal(record_attack, attack_stand)) {
                    proof_hint = std::max(proof_hint, record.proof());
                }
                else if (osl_stand_is_superior_or_equal(attack_stand, record_attack)) {
                    disproof_hint = std::max(disproof_hint, record.disproof());
                }
            }

            if (result.proof_disproof == ProofDisproof::Unknown()) {
                result.proof_disproof = ProofDisproof(
                    std::min(proof_hint, kInitialDominanceProofMax),
                    std::min(disproof_hint, kInitialDominanceDisproofMax));
                ++result.node_count;
            }
            return result;
        }

        const DfpnRecord* exact(const OslmateBoardKey& keys, const Hand black_stand) const {
            const auto it = table_.find(keys);
            if (it == table_.end()) {
                return nullptr;
            }
            for (const DfpnRecord& record : it->second) {
                if (record.stands[Black] == black_stand) {
                    return &record;
                }
            }
            return nullptr;
        }

        void store_oslmate(const Key board_index, const uint64_t board_secondary,
            const std::array<Hand, ColorNum>& stands, DfpnRecord& value) {
            value.stands = stands;
            auto& bucket = table_[make_oslmate_board_key(board_index, board_secondary)];
            for (DfpnRecord& record : bucket) {
                if (same_stands(record, stands)) {
                    // Non-SMP OSL replaces the same-stand record without merging.
                    record = value;
                    return;
                }
            }
            bucket.push_front(value);
            ++total_size_;
        }

        DfpnRecord findProofOracle(const Key board_index, const uint64_t board_secondary, const std::array<Hand, ColorNum>& stands,
            const Color attack_color, const Move last_move) {
            DfpnRecord result(stands);
            const auto it = table_.find(make_oslmate_board_key(board_index, board_secondary));
            if (it == table_.end()) {
                return result;
            }

            const Hand attack_stand = stands[attack_color];
            for (DfpnRecord& record : it->second) {
                if (!record.proof_disproof.isCheckmateSuccess()) {
                    continue;
                }
                if (!osl_stand_is_superior_or_equal(attack_stand, record.proofPieces())) {
                    continue;
                }
                result.setFrom(record);
                ++record.node_count;
                if (record.last_move == last_move) {
                    break;
                }
            }
            return result;
        }

        void run_gc_if_needed() {
            if (total_size_ < growth_limit_ && (growth_limit_ - total_size_) >= growth_limit_ / 8) {
                return;
            }

            const size_t before = total_size_;
            size_t removed = 0;
            for (auto it = table_.begin(); it != table_.end();) {
                auto& bucket = it->second;
                auto prev = bucket.begin();
                while (prev != bucket.end()) {
                    auto cur = std::next(prev);
                    if (cur == bucket.end()) {
                        break;
                    }
                    if (!cur->proof_disproof.isFinal()
                        && cur->node_count < gc_threshold_) {
                        cur = bucket.erase_after(prev);
                        ++removed;
                        continue;
                    }
                    prev = cur;
                }
                const auto first = bucket.begin();
                if (first != bucket.end()
                    && !first->proof_disproof.isFinal()
                    && first->node_count < gc_threshold_) {
                    bucket.pop_front();
                    ++removed;
                }
                if (bucket.empty()) {
                    it = table_.erase(it);
                }
                else {
                    ++it;
                }
            }
            total_size_ -= std::min(total_size_, removed);
            gc_threshold_ += 15;
            static thread_local double memory_limit = 0.75;
            const double memory = osl_memory_use_ratio();
            if (memory > memory_limit) {
                growth_limit_ -= growth_limit_ / 8;
                gc_threshold_ += 15 + gc_threshold_ / 4;
                memory_limit += 0.01;
            }
            if (removed < before * 2 / 3) {
                gc_threshold_ += 15 + gc_threshold_ / 2;
            }
            if ((removed < before * 3 / 5 && memory > 0.75) || removed < before / 2) {
                throw DepthLimitReached();
            }
        }

    private:
        size_t total_size_ = 0;
        size_t growth_limit_ = std::numeric_limits<size_t>::max();
        size_t gc_threshold_ = 10;
    };

    class DfpnPathTable : private RecordTable<std::pair<Hand, PathRecord>> {
    public:
        enum class LoopToDominance {
            NoLoop,
            BadAttackLoop,
        };

        PathRecord* allocate(const Key board_index, const uint64_t board_secondary, const Hand& black_stand,
            const Color attack_color, const int depth, LoopToDominance& loop) {
            auto& bucket = table_[make_oslmate_board_key(board_index, board_secondary)];
            loop = LoopToDominance::NoLoop;
            PathRecord* exact = nullptr;
            for (auto& entry : bucket) {
                if (entry.first == black_stand) {
                    exact = &entry.second;
                    if (loop == LoopToDominance::BadAttackLoop || entry.second.visiting) {
                        break;
                    }
                }
                if (!entry.second.visiting) {
                    continue;
                }
                if (osl_stand_is_superior_or_equal(entry.first, black_stand)) {
                    if (attack_color == Black) {
                        loop = LoopToDominance::BadAttackLoop;
                        if (exact) {
                            break;
                        }
                    }
                }
                else if (osl_stand_is_superior_or_equal(black_stand, entry.first)) {
                    if (attack_color == White) {
                        loop = LoopToDominance::BadAttackLoop;
                        if (exact) {
                            break;
                        }
                    }
                }
            }
            if (exact) {
                exact->distance = std::min(exact->distance, depth);
                return exact;
            }
            bucket.push_front(std::make_pair(black_stand, PathRecord{}));
            bucket.front().second.distance = depth;
            ++total_size_;
            return &bucket.front().second;
        }

        const PathRecord* probe(const Key board_index, const uint64_t board_secondary, const Hand& black_stand) const {
            const auto it = table_.find(make_oslmate_board_key(board_index, board_secondary));
            if (it == table_.end()) {
                return nullptr;
            }
            for (const auto& entry : it->second) {
                if (entry.first == black_stand) {
                    return &entry.second;
                }
            }
            return nullptr;
        }

        void clear() {
            // GCのタイミングで探索順が変わるため、前の反復の件数はGC判定にだけ残す。
            previous_iterations_size_ += size();
            clear_records();
        }

        void reset_for_new_search(const size_t n) {
            clear_records();
            previous_iterations_size_ = 0;
            gc_threshold_ = 10;
            table_.reserve(n);
        }

        size_t size() const { return total_size_; }
        bool needs_gc(const size_t limit) const { return previous_iterations_size_ + size() > limit; }

        size_t run_gc() {
            size_t removed = 0;
            for (auto it = table_.begin(); it != table_.end();) {
                auto& bucket = it->second;
                auto prev = bucket.before_begin();
                for (auto cur = bucket.begin(); cur != bucket.end();) {
                    if (path_record_precious(cur->second, gc_threshold_)) {
                        prev = cur++;
                    }
                    else {
                        cur = bucket.erase_after(prev);
                        ++removed;
                    }
                }
                if (bucket.empty()) {
                    it = table_.erase(it);
                }
                else {
                    ++it;
                }
            }
            total_size_ -= removed;
            gc_threshold_ += 15;
            static thread_local double memory_threshold = 0.8;
            const double memory = osl_memory_use_ratio();
            if (memory > memory_threshold) {
                gc_threshold_ += 15;
                memory_threshold += 1.0 / 128.0;
            }
            return removed;
        }

    private:
        void clear_records() {
            table_.clear();
            total_size_ = 0;
        }

        static bool path_record_precious(const PathRecord& record, const size_t threshold) {
            return record.visiting
                || record.node_count > threshold
                || (!record.twin_paths.empty()
                    && record.node_count > threshold - 10);
        }

        size_t total_size_ = 0;
        size_t previous_iterations_size_ = 0;
        size_t gc_threshold_ = 10;
    };

    struct VisitLock {
        PathRecord* record = nullptr;

        explicit VisitLock(PathRecord* r) : record(r) {
            if (record) {
                assert(!record->visiting);
                record->visiting = true;
            }
        }

        ~VisitLock() {
            if (record) {
                assert(record->visiting);
                record->visiting = false;
            }
        }
    };

    ProofDisproof mark_loop(PathRecord* record, const PathEncoding& path) {
        if (record) {
            record->addTwin(path);
        }
        return ProofDisproof::Unknown();
    }

    ProofDisproof mark_initial_loop(PathRecord* path_record, const PathEncoding& path, DfpnRecord* out_record) {
        if (out_record) {
            *out_record = DfpnRecord{};
        }
        return mark_loop(path_record, path);
    }

    void store_out_exact(DfpnRecord* out_exact, const DfpnRecord& record) {
        if (out_exact) {
            *out_exact = record;
        }
    }

    Square update_delayed_to(const Position& pos, const std::vector<Move>& move_history, DfpnRecord& record,
        Optional<bool>* simulation_suitable = nullptr) {
        const Square king = pos.kingSquare(pos.turn());
        if (record.last_to == SquareNum) {
            const bool suitable = grand_parent_simulation_suitable(move_history);
            if (simulation_suitable) {
                *simulation_suitable = suitable;
            }
            record.last_to = suitable ? move_history.back().to() : king;
        }
        return record.last_to == king ? SquareNum : record.last_to;
    }

    void set_loop_detection_record(DfpnRecord& record, PathRecord* path_record,
        const PathEncoding& path, DfpnRecord* out_exact) {
        record.proof_disproof = mark_loop(path_record, path);
        store_out_exact(out_exact, record);
    }

    bool child_is_loop(const Move move, const ProofDisproof& pdp, const PathRecord* path_record,
        const PathEncoding& current_path) {
        if (!path_record || pdp.isFinal()) {
            return false;
        }
        if (path_record->visiting) {
            return true;
        }
        if (path_record->twin_paths.empty()) {
            return false;
        }
        PathEncoding child_path = current_path;
        child_path.pushMove(move);
        return path_record->hasTwin(child_path);
    }

    bool child_is_loop(const ChildState& child, const PathEncoding& current_path) {
        return child_is_loop(child.move, child.pdp, child.path_record, current_path);
    }

    inline uint32_t slow_increase(const uint32_t n) {
        if (n <= 1) {
            return 1;
        }
        return static_cast<uint32_t>(msb(n) + 1);
    }

    uint64_t adjust_proof_sum(const uint64_t sum, const uint32_t minimum, const uint32_t tolerance) {
        const uint64_t scaled_min = static_cast<uint64_t>(minimum) * kAdHocSumScale;
        if (sum < tolerance && minimum > 0 && sum > scaled_min) {
            return scaled_min + slow_increase(static_cast<uint32_t>(sum - scaled_min));
        }
        return sum;
    }

    inline uint32_t oslmate_attack_child_proof_threshold(const uint32_t threshold_proof,
        const uint32_t second_proof, const uint32_t proof_average, const uint32_t proof_cost) {
        const uint32_t proof_c = static_cast<uint32_t>(std::min<uint64_t>(
            static_cast<uint64_t>(second_proof) + proof_average,
            threshold_proof));
        return proof_c - proof_cost;
    }

    inline uint32_t oslmate_child_sum_threshold(const uint32_t threshold,
        const uint64_t sum, const uint32_t child) {
        return static_cast<uint32_t>(threshold - (sum - child));
    }

    inline bool is_pawn_drop_no_escape(const Move move, const ProofDisproof& pdp) {
        return pdp == ProofDisproof::NoEscape()
            && move.isDrop()
            && move.pieceTypeDropped() == Pawn;
    }

    inline uint64_t child_bit(const size_t index) {
        // OSL uses `1ull << i` directly.  On the reference x64 build the shift
        // count is masked by the target instruction, so preserve that behavior
        // instead of treating indexes >= 64 as absent.
        return 1ull << (index & 63);
    }

    inline void set_no_checkmate_child_in_attack(DfpnRecord& record, const ChildState& child, const size_t index) {
        record.solved |= child_bit(index);
        record.min_pdp = std::min(record.min_pdp, child.pdp.proof);
        assert(child.proof_pieces_type == ProofPiecesType::Disproof);
        record.proof_pieces_candidate = hand_max(record.proof_pieces_candidate, child.proof_pieces);
    }

    inline void set_checkmate_child_in_defense(DfpnRecord& record, const ChildState& child, const size_t index) {
        record.solved |= child_bit(index);
        record.proof_plies = std::max(record.proof_plies, child.proof_plies + 1);
        record.min_pdp = std::min(record.min_pdp, child.pdp.disproof);
        assert(child.proof_pieces_type == ProofPiecesType::Proof);
        record.proof_pieces_candidate = hand_max(record.proof_pieces_candidate, child.proof_pieces);
    }

    void set_checkmate_in_defense(const Position& pos, const Color attack_color, DfpnRecord& record) {
        Hand pieces = record.proof_pieces_candidate;
        if (!is_unblockable_check(pos)) {
            add_monopolized_pieces(pos.hand(oppositeColor(attack_color)), record.stands[attack_color], pieces);
        }
        record.setProofPieces(pieces);
        record.proof_disproof = ProofDisproof::Checkmate();
    }

    constexpr std::array<int, 8> kDirFileDelta = { 1, 0, -1, 1, -1, 1, 0, -1 };
    constexpr std::array<int, 8> kDirRankDelta = { -1, -1, -1, 0, 0, 1, 1, 1 };

    bool is_edge_square(const Square sq) {
        const File file = makeFile(sq);
        const Rank rank = makeRank(sq);
        return file == File1 || file == File9 || rank == Rank1 || rank == Rank9;
    }

    Optional<Square> offset_square(const Square sq, const int file_delta, const int rank_delta) {
        const int file = static_cast<int>(makeFile(sq)) + file_delta;
        const int rank = static_cast<int>(makeRank(sq)) + rank_delta;
        if (!isInSquare(static_cast<File>(file), static_cast<Rank>(rank))) {
            return null_optional;
        }
        return makeSquare(static_cast<File>(file), static_cast<Rank>(rank));
    }

    int orient_for_attacker(const Color attacker, const int delta) {
        return attacker == Black ? delta : -delta;
    }

    int dir_index_from_delta(const Color attacker, const int file_delta, const int rank_delta) {
        if (std::abs(file_delta) > 1 || std::abs(rank_delta) > 1) {
            return -1;
        }
        // kDirFileDelta、kDirRankDelta の逆引き。中央は方向なし。
        static constexpr int directions[3][3] = {
            { 0,  1, 2 },
            { 3, -1, 4 },
            { 5,  6, 7 }
        };
        return directions[1 + orient_for_attacker(attacker, rank_delta)]
                         [1 - orient_for_attacker(attacker, file_delta)];
    }

    Optional<Square> king8_square(const Square king, const int dir_index, const Color attack_color) {
        static const auto neighbors = [] {
            std::array<std::array<Optional<Square>, 8>, SquareNum + 1> table{};
            for (int k = 0; k < SquareNum; ++k) {
                for (size_t d = 0; d < kDirFileDelta.size(); ++d) {
                    table[k][d] = offset_square(static_cast<Square>(k), -kDirFileDelta[d], -kDirRankDelta[d]);
                }
            }
            return table;
        }();
        // 後手は方向を180度反転。盤外と片玉の SquareNum は空のまま。
        return neighbors[king][attack_color == Black ? dir_index : 7 - dir_index];
    }

    Bitboard pinned_pieces_of(const Position& pos, const Color pinned_color) {
        return pinned_color == pos.turn() ? pos.pinnedBB() : pos.discoveredCheckBB<false>();
    }

    bool immediate_same_king_ray(const Square king, const Square lhs, const Square rhs) {
        if (lhs == king) {
            return rhs == king;
        }
        const auto direction = Effect8::directions_of(king, lhs);
        return direction != Effect8::DIRECTIONS_ZERO && direction == Effect8::directions_of(king, rhs);
    }

    inline Bitboard long_attackers_to(const Position& pos, Color attacker, Square target, const Bitboard occupied) {
        const Bitboard lances = pos.bbOf(Lance) & lanceAttackToEdge(oppositeColor(attacker), target);
        return pos.bbOf(attacker) & (
            ((pos.bbOf(Rook, Dragon) | lances) & rookAttack(target, occupied))
            | (pos.bbOf(Bishop, Horse) & bishopAttack(target, occupied)));
    }

    bool has_additional_attack_effect_at(const Position& pos, const Color attacker, const Square target, const Bitboard direct) {
        // 直接の利きが2枚以上なら呼び出し側で判定済み。1枚を外して後ろの利きを調べる。
        assert(direct.popCount() <= 1);
        if (!direct.isAny()) {
            return false;
        }
        const Bitboard without_direct = ~direct;
        return long_attackers_to(pos, attacker, target, pos.occupiedBB() & without_direct).andIsAny(without_direct);
    }

    bool has_enough_defense_effect(const Position& pos, const Color attack_color, const Square target_king,
        const Square sq, const Bitboard& pinned_defense) {
        const Color defense_color = oppositeColor(attack_color);
        Bitboard defenders = effect_set_at(pos, defense_color, sq);
        defenders.clearBit(target_king);
        if (!defenders.isAny()) {
            return false;
        }

        if ((defenders & ~pinned_defense).isAny()) {
            return true;
        }

        while (defenders.isAny()) {
            const Square from = defenders.firstOneFromSQ11();
            if (immediate_same_king_ray(target_king, from, sq)) {
                return true;
            }
        }
        return false;
    }

    King8RuntimeInfo make_king8_runtime_info(const Position& pos, const Color attack_color) {
        const Color defense_color = oppositeColor(attack_color);
        const Square king = pos.kingSquare(defense_color);
        const Bitboard pinned_defense = pinned_pieces_of(pos, defense_color);
        King8RuntimeInfo info;

        for (size_t dir = 0; dir < kDirFileDelta.size(); ++dir) {
            const auto sq = king8_square(king, static_cast<int>(dir), attack_color);
            if (!sq) {
                continue;
            }

            const Piece piece = pos.piece(*sq);
            const bool is_empty = piece == Empty;
            const bool is_attack_piece = !is_empty && pieceToColor(piece) == attack_color;
            const uint8_t bit = static_cast<uint8_t>(1u << dir);
            if (is_empty || is_attack_piece) {
                info.liberty_candidate |= bit;
            }
            const Bitboard direct = effect_set_at(pos, attack_color, *sq);
            if (!direct.isAny()) {
                if (is_empty || is_attack_piece) {
                    info.liberty |= bit;
                    if (is_edge_square(*sq)) {
                        info.edge_liberty |= bit;
                    }
                }
                continue;
            }
            if (is_attack_piece || has_enough_defense_effect(pos, attack_color, king, *sq, pinned_defense)) {
                continue;
            }
            // 移動後にも利きが残る候補を1手詰め判定と証明数の推定で共有する。駒打ちは別に判定する。
            if (direct.popCount() >= 2 || has_additional_attack_effect_at(pos, attack_color, *sq, direct)) {
                info.move_candidate_mask |= bit;
            }
            if (is_empty) {
                info.drop_candidate |= bit;
            }
        }

        if (!info.liberty) {
            return info;
        }
        Bitboard long_attackers = effect_set_at(pos, attack_color, king);
        while (long_attackers.isAny()) {
            const Square from = long_attackers.firstOneFromSQ11();
            // 玉に利く駒のうち、距離が2以上になるのは遠隔駒だけ（桂の距離は1）。
            if (squareDistance(king, from) <= 1) {
                continue;
            }
            const int file_delta = static_cast<int>(makeFile(from)) - static_cast<int>(makeFile(king));
            const int rank_delta = static_cast<int>(makeRank(from)) - static_cast<int>(makeRank(king));
            const int dir_index = dir_index_from_delta(attack_color,
                file_delta == 0 ? 0 : (file_delta > 0 ? 1 : -1),
                rank_delta == 0 ? 0 : (rank_delta > 0 ? 1 : -1));
            if (dir_index >= 0) {
                info.liberty &= static_cast<uint8_t>(~(1u << dir_index));
            }
        }

        return info;
    }

    class King8InfoCache {
    public:
        King8RuntimeInfo get(const Position& pos, const Color attack_color) {
            const Key key = pos.getBoardKey();
            Entry& entry = entries_[index(key, attack_color)];
            if (!entry.valid || entry.board_key != key || entry.attack_color != attack_color) {
                entry.valid = true;
                entry.board_key = key;
                entry.attack_color = static_cast<uint8_t>(attack_color);
                entry.info = make_king8_runtime_info(pos, attack_color);
            }
            return entry.info;
        }

    private:
        static constexpr size_t kEntryCount = 4096;
        struct Entry {
            Key board_key = 0;
            uint8_t attack_color = Black;
            bool valid = false;
            King8RuntimeInfo info{};
        };

        static size_t index(uint64_t key, const Color attack_color) {
            key ^= key >> 32;
            key ^= key >> 16;
            key ^= static_cast<uint64_t>(attack_color) << 7;
            return static_cast<size_t>(key) & (kEntryCount - 1);
        }

        std::array<Entry, kEntryCount> entries_{};
    };

    King8RuntimeInfo king8_runtime_info_at(const Position& pos, const Color attack_color) {
        static thread_local King8InfoCache cache;
        return cache.get(pos, attack_color);
    }

    King8RuntimeInfo reset_edge_from_liberty_runtime(King8RuntimeInfo info) {
        info.liberty &= static_cast<uint8_t>(~info.edge_liberty);
        info.liberty_count = static_cast<uint8_t>(count1s(info.liberty));
        return info;
    }

    int liberty_after_all_drop_runtime(const Position& pos, const Color attack_color, const King8RuntimeInfo& info) {
        int result = static_cast<int>(info.liberty_count) - 1;
        if (result < 2) {
            return 1;
        }
        if (!info.drop_candidate || !pos.hand(attack_color).value()) {
            return result;
        }

        const auto& tables = proof_number_runtime_tables();
        const uint16_t liberty_drop_mask = info.liberty_drop_mask();
        const uint8_t piece_mask = stand_piece_mask(pos, attack_color);
        for (; result > 1 && (piece_mask & tables.drop_liberty[liberty_drop_mask][result - 1]) != 0; --result) {
        }
        return result;
    }

    bool has_pmajor_runtime(const Position& pos, const Color attack_color, const Square king) {
        Bitboard majors = pos.bbOf(Bishop, Horse, Rook, Dragon) & pos.bbOf(attack_color);
        const Rank relative_rank = makeRank(inverseIfWhite(attack_color, king));
        while (majors.isAny()) {
            const Square from = majors.firstOneFromSQ11();
            const PieceType piece_type = pieceToPieceType(pos.piece(from));
            if (relative_rank > Rank3 && (piece_type & PTPromote) == 0 && !canPromote(attack_color, from)) {
                continue;
            }
            if ((Position::attacksFrom(piece_type, attack_color, from, pos.occupiedBB()) & kingAttack(king)).isAny()) {
                return true;
            }
        }
        return false;
    }

    int liberty_after_all_move_runtime(const Position& pos, const Color attack_color, const Square king,
        const King8RuntimeInfo& info, const uint8_t move_candidate_mask) {
        const auto& tables = proof_number_runtime_tables();

        const int major = tables.pmajor_liberty[info.liberty][move_candidate_mask];
        const int promote = tables.promote_liberty[info.liberty][move_candidate_mask];
        const int other = tables.other_move_liberty[info.liberty][move_candidate_mask];
        if ((major == promote && promote == other) || has_pmajor_runtime(pos, attack_color, king)) {
            return major;
        }
        if (promote == other) {
            return promote;
        }

        const Rank relative_rank = makeRank(inverseIfWhite(attack_color, king));
        bool promoted_area = relative_rank == Rank1 || relative_rank == Rank2;
        if (!promoted_area) {
            const auto front = offset_square(king, 0, attack_color == Black ? 1 : -1);
            // OSL の hasEffectByPtype<GOLD> は金と同じ動きの成駒を含めない。
            promoted_area = front && goldAttack(oppositeColor(attack_color), *front).andIsAny(pos.bbOf(Gold, attack_color));
        }

        return promoted_area ? promote : other;
    }

    int disproof_after_all_check_runtime(const Position& pos, const Color attack_color,
        const King8RuntimeInfo& info, const uint8_t move_candidate_mask) {
        int num_checks = count1s(move_candidate_mask);
        const int drop_scale = (pos.hand(attack_color).exists<HGold>() ? 1 : 0)
            + (pos.hand(attack_color).exists<HSilver>() ? 1 : 0);
        if (drop_scale > 0) {
            num_checks += count1s(info.drop_candidate) * drop_scale;
        }
        return std::max(1, num_checks);
    }

    ProofDisproof fixed_attack_estimation_zero(const Position& pos, const Color attack_color) {
        const Square king = pos.kingSquare(oppositeColor(attack_color));
        const King8RuntimeInfo info = reset_edge_from_liberty_runtime(king8_runtime_info_at(pos, attack_color));
        const uint8_t move_mask = info.move_candidate_mask;
        int proof = liberty_after_all_drop_runtime(pos, attack_color, info);
        // 移動候補がなければ、どの推定表でも証明数はこれ以上減らない。
        if (proof >= 2 && move_mask != 0) {
            proof = std::min(proof, liberty_after_all_move_runtime(pos, attack_color, king, info, move_mask));
        }
        const int disproof = disproof_after_all_check_runtime(pos, attack_color, info, move_mask);
        return { static_cast<uint32_t>(proof), static_cast<uint32_t>(disproof) };
    }

    int osl_piece_iteration_key(const Position& pos, const Square square) {
        return osl_piece_number_group_key(pieceToPieceType(pos.piece(square))) * 256 + osl_square_index(square);
    }

    struct MoveWithSortKey {
        Move move;
        uint32_t key;
    };

    // AddEffectWithEffect::generateKing の生成順。玉の正面へ動く手の後、
    // 歩・香を打つ前に、盤上の香による開き王手と離れた王手を調べる。
    enum class DfpnCheckGenerationPhase : uint8_t {
        U, LanceLong, DropPawn, DropLance, Knight, UL, UR, L, R, D, DL, DR,
        RookLong, BishopLong, DropGold, DropSilver, DropBishop, DropRook, Other
    };

    int dfpn_check_adjacent_dir_index(const Color attacker, const Square king, const Square to) {
        // Match OSL DirectionTraits<Dir>::blackDx/blackDy.  OSL
        // AddEffectWithEffect checks pos = target - offset, so the delta here
        // is king - move.to, not move.to - king.
        const int file_delta = static_cast<int>(makeFile(king)) - static_cast<int>(makeFile(to));
        const int rank_delta = static_cast<int>(makeRank(king)) - static_cast<int>(makeRank(to));
        return dir_index_from_delta(attacker, file_delta, rank_delta);
    }

    DfpnCheckGenerationPhase dfpn_check_adjacent_phase(const int dir_index) {
        using Phase = DfpnCheckGenerationPhase;
        constexpr std::array<Phase, 8> phases = {
            Phase::UL, Phase::U, Phase::UR, Phase::L, Phase::R, Phase::DL, Phase::D, Phase::DR
        };
        return phases[dir_index];
    }

    int dfpn_check_knight_side_index(const Color attacker, const Square king, const Square to) {
        const int file_delta = static_cast<int>(makeFile(king)) - static_cast<int>(makeFile(to));
        const int rank_delta = static_cast<int>(makeRank(king)) - static_cast<int>(makeRank(to));
        const int oriented_file = orient_for_attacker(attacker, file_delta);
        const int oriented_rank = orient_for_attacker(attacker, rank_delta);
        if (oriented_file == 1 && oriented_rank == -2) {
            return 0;
        }
        if (oriented_file == -1 && oriented_rank == -2) {
            return 1;
        }
        return 2;
    }

    int dfpn_check_line_dir_index(const Color attacker, const Square king, const Square to) {
        const int file_delta = static_cast<int>(makeFile(king)) - static_cast<int>(makeFile(to));
        const int rank_delta = static_cast<int>(makeRank(king)) - static_cast<int>(makeRank(to));
        const int file_step = file_delta == 0 ? 0 : (file_delta > 0 ? 1 : -1);
        const int rank_step = rank_delta == 0 ? 0 : (rank_delta > 0 ? 1 : -1);
        if (!(file_delta == 0 || rank_delta == 0 || std::abs(file_delta) == std::abs(rank_delta))) {
            return -1;
        }
        return dir_index_from_delta(attacker, file_step, rank_step);
    }

    int dfpn_check_knight_subphase(const Position& pos, const Color attacker, const Move move) {
        const int side = dfpn_check_knight_side_index(attacker, pos.kingSquare(oppositeColor(attacker)), move.to());
        return side * 2 + (move.isDrop() ? 1 : 0);
    }

    int dfpn_check_gold_drop_subphase(const int dir_index) {
        switch (dir_index) {
        case 1: return 0;
        case 0: return 1;
        case 2: return 2;
        case 3: return 3;
        case 4: return 4;
        case 6: return 5;
        default: return 6;
        }
    }

    int dfpn_check_silver_drop_subphase(const int dir_index) {
        switch (dir_index) {
        case 5: return 0;
        case 7: return 1;
        case 1: return 2;
        case 0: return 3;
        case 2: return 4;
        default: return 5;
        }
    }

    int dfpn_check_bishop_drop_subphase(const int dir_index) {
        switch (dir_index) {
        case 5: return 0;
        case 7: return 1;
        case 0: return 2;
        case 2: return 3;
        default: return 4;
        }
    }

    int dfpn_check_rook_drop_subphase(const int dir_index) {
        switch (dir_index) {
        case 1: return 0;
        case 3: return 1;
        case 4: return 2;
        case 6: return 3;
        default: return 4;
        }
    }

    // discoveredCheckBB に含まれる駒の後ろから王手をかける駒を探す。
    Square dfpn_check_long_pinner(const Position& pos, const Color attacker,
        const Square king, const Square from) {
        Bitboard occupied_without_blocker = pos.occupiedBB();
        occupied_without_blocker.xorBit(from);

        Bitboard pinners = long_attackers_to(pos, attacker, king, occupied_without_blocker);
        while (pinners) {
            const Square pinner = pinners.firstOneFromSQ11();
            if ((betweenBB(pinner, king) & pos.occupiedBB()) == setMaskBB(from)) {
                return pinner;
            }
        }
        assert(false);
        return from;
    }

    DfpnCheckGenerationPhase dfpn_check_move_phase(const Position& pos, const Move move, const Square generator) {
        using Phase = DfpnCheckGenerationPhase;
        if (move.isDrop()) {
            switch (move.pieceTypeDropped()) {
            case Pawn: return Phase::DropPawn;
            case Lance: return Phase::DropLance;
            case Knight: return Phase::Knight;
            case Gold: return Phase::DropGold;
            case Silver: return Phase::DropSilver;
            case Bishop: return Phase::DropBishop;
            case Rook: return Phase::DropRook;
            default: return Phase::Other;
            }
        }

        const PieceType generator_type = pieceToPieceType(pos.piece(generator));
        if (generator == move.from()) {
            if (generator_type == Knight && !move.isPromotion()) {
                return Phase::Knight;
            }
            const Square king = pos.kingSquare(oppositeColor(pos.turn()));
            const int dir = dfpn_check_adjacent_dir_index(pos.turn(), king, move.to());
            if (dir >= 0) {
                return dfpn_check_adjacent_phase(dir);
            }
        }
        switch (unpromote_piece_type(generator_type)) {
        case Lance: return Phase::LanceLong;
        case Rook: return Phase::RookLong;
        case Bishop: return Phase::BishopLong;
        default: return Phase::Other;
        }
    }

    int dfpn_check_move_subphase(const Position& pos, const Move move, const DfpnCheckGenerationPhase phase) {
        using Phase = DfpnCheckGenerationPhase;
        const Color attacker = pos.turn();
        const Square king = pos.kingSquare(oppositeColor(attacker));
        switch (phase) {
        case Phase::Knight:
            return dfpn_check_knight_subphase(pos, attacker, move);
        case Phase::DropGold:
            return dfpn_check_gold_drop_subphase(dfpn_check_adjacent_dir_index(attacker, king, move.to()));
        case Phase::DropSilver:
            return dfpn_check_silver_drop_subphase(dfpn_check_adjacent_dir_index(attacker, king, move.to()));
        case Phase::DropBishop:
            return dfpn_check_bishop_drop_subphase(dfpn_check_line_dir_index(attacker, king, move.to()));
        case Phase::DropRook:
            return dfpn_check_rook_drop_subphase(dfpn_check_line_dir_index(attacker, king, move.to()));
        default:
            return 0;
        }
    }

    int dfpn_open_check_order(const Position& pos, const Square king, const Move move) {
        const Square from = move.from();
        const Square to = move.to();
        // 遠隔駒と玉を結ぶ線上で玉の隣へ進む手は、線を開ける手の後。
        if (isAligned<true>(from, to, king)) {
            return SquareNum;
        }
        if (squareRelation(from, to) == DirecMisc) {
            // 桂は左、右の順に跳ねる。
            return orient_for_attacker(pos.turn(), makeFile(to) - makeFile(from)) > 0 ? 0 : 1;
        }
        // PieceOnBoard::generateLance は香だけ遠い升から生成する。
        const PieceType type = pieceToPieceType(pos.piece(from));
        if (type == Lance) {
            return -squareDistance(from, to);
        }
        // OSL PieceOnBoard は反対方向を対にして近い升から生成する。
        // UL, DR, UR, DL, U, D, L, R の順。玉は U, D が UR, DL より先。
        constexpr std::array<int, 8> order = { 0, 4, 2, 6, 7, 3, 5, 1 };
        constexpr std::array<int, 8> king_order = { 0, 2, 4, 6, 7, 5, 3, 1 };
        const int dir = dfpn_check_line_dir_index(pos.turn(), to, from);
        const int group = type == King ? king_order[dir] : order[dir];
        return group * 9 + squareDistance(from, to);
    }

    int dfpn_long_check_order(const Move move, const DfpnCheckGenerationPhase phase) {
        // 飛車は縦移動の後に横移動。角は筋と段の和が同じ斜線を先に調べる。
        // 龍・馬の一歩の移動は升順。
        const Square from = move.from();
        const Square to = move.to();
        if (phase == DfpnCheckGenerationPhase::RookLong && squareDistance(from, to) > 1) {
            if (makeFile(from) == makeFile(to)) return 0;
            if (makeRank(from) == makeRank(to)) return 1;
        }
        if (phase == DfpnCheckGenerationPhase::BishopLong) {
            if (makeFile(from) + makeRank(from) == makeFile(to) + makeRank(to)) return 0;
            if (makeFile(from) - makeRank(from) == makeFile(to) - makeRank(to)) return 1;
        }
        return osl_square_index(to);
    }

    template <class MoveContainer>
    void sort_moves(const Position& pos, const Color turn, MoveContainer& moves) {
        if (moves.size() < 2) {
            return;
        }
        const auto sort_key = [&](const Move move) -> uint32_t {
            const int attack_support = effect_count(pos, turn, move.to()) + (move.isDrop() ? 1 : 0);
            const int defense_support = effect_count(pos, oppositeColor(turn), move.to());
            const int move_sort_turn_sign = turn == Black ? 1 : -1;
            const int file = static_cast<int>(makeFile(move.to())) + 1;
            const int to_y = move_sort_turn_sign * (static_cast<int>(makeRank(move.to())) + 1);
            const int to_x = (5 - std::abs(5 - file)) * 2 + (file > 5 ? 1 : 0);
            int from_to = (to_y * 16 + to_x) * 256;
            if (move.isDrop()) {
                from_to += osl_ptype_index(move.pieceTypeDropped());
            }
            else {
                from_to += osl_square_index(move.from());
            }
            return ((attack_support > defense_support) ? 0x80000000u : 0u)
                | (static_cast<uint32_t>(from_to + 65536) << 1)
                | (move.isPromotion() ? 1u : 0u);
        };
        const auto sort_segment = [&](const size_t begin, const size_t end) {
            if (end <= begin + 1) {
                return;
            }
            std::array<MoveWithSortKey, kCheckOrEscapeMoveCapacity> keyed;
            assert(end - begin <= keyed.size());
            for (size_t i = begin; i < end; ++i) {
                keyed[i - begin] = MoveWithSortKey{ moves[i], sort_key(moves[i]) };
            }
            std::sort(keyed.begin(), keyed.begin() + static_cast<std::ptrdiff_t>(end - begin),
                [](const MoveWithSortKey& lhs, const MoveWithSortKey& rhs) {
                    return lhs.key > rhs.key;
                });
            for (size_t i = 0; i < end - begin; ++i) {
                moves[begin + i] = keyed[i].move;
            }
        };

        size_t last_sorted = 0;
        size_t cur = 0;
        PieceType last_piece_type = Occupied;
        for (; cur < moves.size(); ++cur) {
            const Move move = moves[cur];
            if (move.isDrop()) {
                continue;
            }
            const Piece piece = pos.piece(move.from());
            const PieceType piece_type = piece != Empty ? pieceToPieceType(piece) : move.pieceTypeFrom();
            if (piece_type == last_piece_type) {
                continue;
            }
            sort_segment(last_sorted, cur);
            last_sorted = cur;
            last_piece_type = piece_type;
        }
        sort_segment(last_sorted, cur);
    }

    struct CheckEffect {
        uint8_t uncovered = 0;
        bool has_effect = false;

        LibertyEstimate estimate(const uint8_t liberties) const {
            const uint8_t count = static_cast<uint8_t>(count1s(liberties & uncovered));
            return { std::max<uint8_t>(count, 1), has_effect };
        }
    };

    struct CheckEffectMasks {
        CheckEffect adjacent;
        CheckEffect distant;
        uint8_t blocking = 0;
    };

    const CheckEffectMasks& check_effect_masks(const PieceType piece_type, const int dir_index) {
        // Use the same attacker-relative geometry for mate checks and liberty estimates.
        static const auto table = []() {
            std::array<std::array<CheckEffectMasks, 8>, PieceTypeNum> masks{};
            for (int piece = Occupied; piece < PieceTypeNum; ++piece) {
                const Bitboard attacks = Position::attacksFrom(static_cast<PieceType>(piece), Black, SQ55, allZeroBB());
                const auto reaches = [&](const int dx, const int dy) {
                    // All offsets are at most three squares from the center.
                    return attacks.isSet(*offset_square(SQ55, dx, dy));
                };
                for (size_t dir = 0; dir < kDirFileDelta.size(); ++dir) {
                    CheckEffectMasks& mask = masks[piece][dir];
                    const int dx = kDirFileDelta[dir];
                    const int dy = kDirRankDelta[dir];
                    mask.distant.has_effect = reaches(2 * dx, 2 * dy);
                    mask.adjacent.has_effect = reaches(dx, dy) || mask.distant.has_effect;
                    for (size_t other = 0; other < kDirFileDelta.size(); ++other) {
                        const uint8_t bit = static_cast<uint8_t>(1u << other);
                        const int x = kDirFileDelta[other];
                        const int y = kDirRankDelta[other];
                        if (!reaches(2 * dx - x, 2 * dy - y)) {
                            mask.distant.uncovered |= bit;
                        }
                        if (other == dir || reaches(dx - x, dy - y)) {
                            continue;
                        }
                        mask.adjacent.uncovered |= bit;
                        const bool aligned = dx == x || dy == y || std::abs(dx - x) == std::abs(dy - y);
                        if (mask.adjacent.has_effect && aligned && !(dx == -x && dy == -y)) {
                            mask.blocking |= bit;
                        }
                    }
                }
            }
            return masks;
        }();
        return table[piece_type][dir_index];
    }

    bool immediate_can_checkmate_drop_ptype(const PieceType piece_type, const int dir_index, const uint8_t liberty_mask) {
        const auto& effect = check_effect_masks(piece_type, dir_index).adjacent;
        // A dropped piece cannot cover its own square.
        return effect.has_effect && (liberty_mask & (effect.uncovered | (1u << dir_index))) == 0;
    }

    bool immediate_slow_drop_ok(const Position& pos, const Color attack_color,
        const Square target_king, const Square drop, const PieceType piece_type, const int dir_index,
        const King8RuntimeInfo& king8_info) {
        unsigned int blocking_mask = check_effect_masks(piece_type, dir_index).blocking & king8_info.liberty_candidate;
        if (blocking_mask == 0) {
            return true;
        }

        const Bitboard long_effect = effect_set_at(pos, attack_color, drop)
            & pos.bbOf(Lance, Bishop, Rook, Horse, Dragon);
        if (!long_effect.isAny()) {
            return true;
        }
        while (blocking_mask != 0) {
            const int blocking_dir = firstOneFromLSB(blocking_mask);
            blocking_mask &= blocking_mask - 1;
            const auto pos1 = king8_square(target_king, blocking_dir, attack_color);
            if (!pos1) {
                continue;
            }
            const Bitboard effect_at_pos1 = effect_set_at(pos, attack_color, *pos1);
            const int attack_effect_count = effect_at_pos1.popCount();
            if (attack_effect_count > 1) {
                continue;
            }
            Bitboard long_effect1 = effect_at_pos1 & long_effect;
            if (long_effect1.isAny()) {
                const Square from = long_effect1.firstOneFromSQ11();
                if (betweenBB(from, *pos1).isSet(drop)) {
                    return false;
                }
            }
        }

        return true;
    }

    bool immediate_candidate_preserves_liberty_candidate_effect(const Position& pos, const Color attack_color,
        const Square target_king, const Move move, unsigned int mask) {
        if (mask == 0) {
            return true;
        }

        const Square from = move.from();
        const Square to = move.to();

        while (mask != 0) {
            const int liberty_dir = firstOneFromLSB(mask);
            mask &= mask - 1;
            const auto pos1 = king8_square(target_king, liberty_dir, attack_color);
            if (!pos1) {
                continue;
            }

            Bitboard remaining = effect_set_at(pos, attack_color, *pos1);
            remaining.clearBit(from);
            // 着手先で遮られない利きが一つでもあればよい。
            while (remaining.isAny()) {
                const Square attacker_sq = remaining.constFirstOneFromSQ11();
                if (!betweenBB(attacker_sq, *pos1).isSet(to)) {
                    break;
                }
                remaining.clearBit(attacker_sq);
            }
            if (!remaining.isAny()) {
                return false;
            }
        }

        return true;
    }

    bool immediate_opponent_long_effect_follows(const Position& pos, const Color attack_color, const Move move) {
        if (move.pieceTypeFrom() == Knight) {
            return false;
        }

        const Color defense_color = oppositeColor(attack_color);
        Bitboard occupied_without_from = pos.occupiedBB();
        occupied_without_from.clearBit(move.from());
        // 移動元を空けたことで新たに着手先に届く相手の利きだけを調べる。
        const Bitboard before = effect_set_at(pos, defense_color, move.to());
        return long_attackers_to(pos, defense_color, move.to(), occupied_without_from).andIsAny(~before);
    }

    bool immediate_reject_prook_false_positive(const Position& pos, const Color attack_color,
        const Square target_king, const Move move) {
        if (move.pieceTypeTo() != Dragon) {
            return false;
        }

        const Square from = move.from();
        const Square to = move.to();
        const int dx = static_cast<int>(makeFile(target_king)) - static_cast<int>(makeFile(to));
        const int dy = static_cast<int>(makeRank(target_king)) - static_cast<int>(makeRank(to));
        if (std::abs(dx) != 1 || std::abs(dy) != 1) {
            return false;
        }

        const Color defense_color = oppositeColor(attack_color);

        const auto rejects_by_escape_square = [&](const Optional<Square>& pos2) {
            if (!pos2) {
                return false;
            }
            const Piece piece2 = pos.piece(*pos2);
            if (piece2 != Empty && pieceToColor(piece2) == defense_color) {
                return false;
            }
            Bitboard remaining = effect_set_at(pos, attack_color, *pos2);
            remaining.clearBit(from);
            return !remaining.isAny();
        };
        const auto moved_piece_matches_offset = [&](const int file_delta, const int rank_delta) {
            const auto sq = offset_square(target_king, file_delta, rank_delta);
            return sq && *sq == from;
        };
        const auto piece_attacks_to = [&](const Square piece_sq, const Square dst) {
            const Piece piece = pos.piece(piece_sq);
            if (piece == Empty) {
                return false;
            }
            return Position::attacksFrom(pieceToPieceType(piece), pieceToColor(piece), piece_sq, pos.occupiedBB()).isSet(dst);
        };

        {
            const auto pos1 = offset_square(to, dx, 0);
            if (pos1) {
                const Piece p1 = pos.piece(*pos1);
                if (p1 != Empty) {
                    const auto pos2 = offset_square(to, dx * 2, 0);
                    if (rejects_by_escape_square(pos2)) {
                        return true;
                    }
                    if (moved_piece_matches_offset(0, -2 * dy) && piece_attacks_to(*pos1, to)) {
                        return true;
                    }
                }
            }
        }
        {
            const auto pos1 = offset_square(to, 0, dy);
            if (pos1) {
                const Piece p1 = pos.piece(*pos1);
                if (p1 != Empty) {
                    const auto pos2 = offset_square(to, 0, 2 * dy);
                    if (rejects_by_escape_square(pos2)) {
                        return true;
                    }
                    if (moved_piece_matches_offset(-2 * dx, 0) && piece_attacks_to(*pos1, to)) {
                        return true;
                    }
                }
            }
        }

        return false;
    }

    LibertyEstimate effective_check_short(const PieceType piece_type, const int dir_index, const uint8_t liberty_mask) {
        if (piece_type == King) {
            return { 0, false };
        }
        return check_effect_masks(piece_type, dir_index).adjacent.estimate(liberty_mask);
    }

    ProofNumberRuntimeTables::ProofNumberRuntimeTables() {
        // All directions in the masks are relative to the attacker.
        for (int liberty_mask = 0; liberty_mask < 0x100; ++liberty_mask) {
            const uint8_t liberty_count = static_cast<uint8_t>(count1s(liberty_mask));
            std::array<std::array<LibertyEstimate, 8>, PieceTypeNum> short_liberties{};
            if (liberty_count > 2) {
                for (int piece = Pawn; piece < PieceTypeNum; ++piece) {
                    for (size_t dir = 0; dir < kDirFileDelta.size(); ++dir) {
                        short_liberties[piece][dir] = effective_check_short(
                            static_cast<PieceType>(piece), static_cast<int>(dir), static_cast<uint8_t>(liberty_mask));
                    }
                }

                for (int drop_mask = 0; drop_mask < 0x100; ++drop_mask) {
                    const int liberty_drop_mask = (liberty_mask << 8) | drop_mask;
                    // 逃げ道と重なる方向を除いた行は、昇順の走査で既に計算済み。
                    const int effective_drop_mask = drop_mask & ~liberty_mask;
                    if (effective_drop_mask != drop_mask) {
                        drop_liberty[liberty_drop_mask] = drop_liberty[(liberty_mask << 8) | effective_drop_mask];
                        continue;
                    }
                    for (size_t piece_index = 0; piece_index < kStandPieceTypes.size(); ++piece_index) {
                        const PieceType piece_type = kStandPieceTypes[piece_index];
                        uint8_t minimum_liberty = liberty_count;
                        for (unsigned bits = drop_mask; bits; bits &= bits - 1) {
                            const int dir = firstOneFromLSB(bits);
                            const LibertyEstimate estimate = short_liberties[piece_type][dir];
                            if (estimate.has_effect) {
                                minimum_liberty = std::min(minimum_liberty, estimate.liberty);
                            }
                        }
                        for (int value = minimum_liberty; value < liberty_count; ++value) {
                            drop_liberty[liberty_drop_mask][value] |= static_cast<uint8_t>(1u << piece_index);
                        }
                    }
                }
            }

            for (int move_mask = 0; move_mask < 0x100; ++move_mask) {
                const bool overlaps = (liberty_mask & move_mask) != 0;
                uint8_t pmajor = overlaps ? 8 : static_cast<uint8_t>(std::max(1, liberty_count - 1));
                uint8_t promote = pmajor;
                uint8_t other = pmajor;
                if (!overlaps && liberty_count > 2) {
                    for (unsigned bits = move_mask; bits; bits &= bits - 1) {
                        const int dir = firstOneFromLSB(bits);
                        pmajor = std::min(pmajor, short_liberties[Dragon][dir].liberty);
                        pmajor = std::min(pmajor, short_liberties[Horse][dir].liberty);
                        for (const PieceType piece_type : kStandPieceTypes) {
                            const LibertyEstimate estimate = short_liberties[piece_type][dir];
                            if (!estimate.has_effect) {
                                continue;
                            }
                            promote = std::min(promote, estimate.liberty);
                            if (dir != 1 || piece_type != Gold) {
                                other = std::min(other, estimate.liberty);
                            }
                        }
                    }
                }
                pmajor_liberty[liberty_mask][move_mask] = pmajor;
                promote_liberty[liberty_mask][move_mask] = promote;
                other_move_liberty[liberty_mask][move_mask] = other;
            }
        }
    }

    const ProofNumberRuntimeTables& proof_number_runtime_tables() {
        static const ProofNumberRuntimeTables tables;
        return tables;
    }

    uint8_t stand_piece_mask(const Position& pos, const Color attack_color) {
        uint8_t mask = 0;
        for (size_t piece_index = 0; piece_index < kStandPieceTypes.size(); ++piece_index) {
            const HandPiece hand_piece = pieceTypeToHandPiece(kStandPieceTypes[piece_index]);
            if (pos.hand(attack_color).exists(hand_piece)) {
                mask |= static_cast<uint8_t>(1u << piece_index);
            }
        }
        return mask;
    }

    // attack_support includes the checking piece for a drop.
    int estimate_attack_liberty(const Position& pos, const Color attacker, const King8RuntimeInfo& info,
        const Move move, const int attack_support, const int defense_support) {
        PieceType piece_type = osl_move_ptype(pos, move);
        if (piece_type == Knight) {
            return std::max(1, info.liberty_count + defense_support);
        }

        const Square king = pos.kingSquare(oppositeColor(attacker));
        const Square to = move.to();
        const int fallback = std::max(1, info.liberty_count - 1);
        const int dir_index = dfpn_check_line_dir_index(attacker, king, to);
        if (dir_index < 0) {
            return fallback;
        }

        const int distance = squareDistance(king, to);
        if (distance > 2) {
            if (!isSlider(piece_type)) {
                return fallback;
            }
            piece_type = unpromote_piece_type(piece_type);
        }

        const bool neighboring = distance == 1;
        const LibertyEstimate liberty = neighboring
            ? effective_check_short(piece_type, dir_index, info.liberty)
            : check_effect_masks(piece_type, dir_index).distant.estimate(info.liberty);
        if (liberty.liberty == 0) {
            return fallback;
        }
        int value = liberty.liberty + defense_support;
        if (!neighboring && liberty.has_effect) {
            ++value;
        }
        if (neighboring) {
            if (attack_support >= 2 || (!move.isDrop()
                && has_additional_attack_effect_at(pos, attacker, to, effect_set_at(pos, attacker, to)))) {
                --value;
            }
        }
        return std::max(value, 1);
    }

    bool is_unattacked_drop_escape(const Position& pos, const Color attack_color, const Move move) {
        return move.isDrop() && !effect_has_at(pos, oppositeColor(attack_color), move.to());
    }

    enum class LongDropClass : uint8_t {
        Lance,
        Bishop,
        Rook,
        None,
    };

    bool has_unblockable_effect_to_king(const PieceType piece_type, const Color attack_color, const Square from, const Square king) {
        const int file_delta = orient_for_attacker(
            attack_color,
            static_cast<int>(makeFile(king)) - static_cast<int>(makeFile(from)));
        const int rank_delta = orient_for_attacker(
            attack_color,
            static_cast<int>(makeRank(king)) - static_cast<int>(makeRank(from)));
        const int abs_file = std::abs(file_delta);
        const int abs_rank = std::abs(rank_delta);
        const bool adjacent = std::max(abs_file, abs_rank) == 1;

        switch (piece_type) {
        case Pawn:
            return file_delta == 0 && rank_delta == -1;
        case Lance:
            return file_delta == 0 && rank_delta == -1;
        case Knight:
            return abs_file == 1 && rank_delta == -2;
        case Silver:
            return adjacent
                && (rank_delta == -1 || (abs_file == 1 && rank_delta == 1));
        case Gold:
        case ProPawn:
        case ProLance:
        case ProKnight:
        case ProSilver:
            return adjacent && !(abs_file == 1 && rank_delta == 1);
        case Bishop:
            return adjacent && abs_file == abs_rank;
        case Rook:
            return adjacent && ((abs_file == 0 && abs_rank == 1) || (abs_file == 1 && abs_rank == 0));
        case Horse:
            return adjacent;
        case Dragon:
            return adjacent;
        case King:
            return adjacent;
        default:
            return false;
        }
    }

    LongDropClass long_drop_attack_class(const Position& pos, const Color attack_color, const Move move, const Square king) {
        PieceType effect_type = Occupied;
        if (move.isDrop()) {
            effect_type = move.pieceTypeDropped();
        }
        else {
            const PieceType ptype = osl_move_ptype(pos, move);
            if ((ptype != Horse && ptype != Dragon)
                || move.isCapture()
                || move.isPromotion()
                || effect_has_at(pos, oppositeColor(attack_color), move.to())) {
                return LongDropClass::None;
            }
            effect_type = ptype;
        }

        if (has_unblockable_effect_to_king(effect_type, attack_color, move.to(), king)) {
            return LongDropClass::None;
        }

        switch (unpromote_piece_type(effect_type)) {
        case Rook:
            return LongDropClass::Rook;
        case Bishop:
            return LongDropClass::Bishop;
        default:
            return LongDropClass::Lance;
        }
    }

    ProofDisproof estimate_attack_pdp_with_support(const Position& pos, const Color attacker,
        const King8RuntimeInfo& king8_info, const Move move, const int attack_support, const int defense_support) {
        uint32_t proof = static_cast<uint32_t>(estimate_attack_liberty(
            pos, attacker, king8_info, move, attack_support, defense_support));
        if (defense_support >= 2) {
            ++proof;
        }

        const PieceType captured = unpromote_piece_type(move.cap());
        if (attack_support > defense_support || captured == Silver || captured == Gold) {
            return { proof, 2 };
        }
        return { proof + 1, 1 };
    }

    int attack_proof_cost_with_support(const Position& pos, const Move move,
        const int attack_support, const int defense_support) {
        static constexpr std::array<int8_t, PieceTypeNum> kAttackSacrificeCost = {
            0,  // Occupied
            1,  // Pawn
            2,  // Lance
            2,  // Knight
            2,  // Silver
            3,  // Bishop
            3,  // Rook
            4,  // Gold
            0,  // King
            1,  // ProPawn
            2,  // ProLance
            2,  // ProKnight
            2,  // ProSilver
            4,  // Horse
            4   // Dragon
        };

        if (attack_support > defense_support) {
            return 0;
        }

        int proof = kAttackSacrificeCost[static_cast<size_t>(osl_move_ptype(pos, move))];
        if (defense_support >= 2 && attack_support == defense_support) {
            proof /= 2;
        }
        return proof;
    }

    class EffectSetCache {
    public:
        Bitboard get(const Position& pos, const Color c, const Square sq) {
            return effects_[ensure_effect(pos, c, sq)];
        }

        int count(const Position& pos, const Color c, const Square sq) {
            const size_t offset = ensure_effect(pos, c, sq);
            if (counts_[offset] < 0) {
                counts_[offset] = static_cast<int8_t>(effects_[offset].popCount());
            }
            return counts_[offset];
        }

    private:
        void ensure_position(const Position& pos) {
            const Key key = pos.getBoardKey();
            if (valid_ && board_key_ == key) {
                return;
            }
            valid_ = true;
            board_key_ = key;
            ++generation_;
            if (generation_ == 0) {
                known_generation_.fill(0);
                generation_ = 1;
            }
        }

        size_t ensure_effect(const Position& pos, const Color c, const Square sq) {
            ensure_position(pos);
            const size_t offset = static_cast<size_t>(c) * static_cast<size_t>(SquareNum) + static_cast<size_t>(sq);
            if (known_generation_[offset] != generation_) {
                known_generation_[offset] = generation_;
                effects_[offset] = pos.attackersTo(c, sq);
                counts_[offset] = -1;
            }
            return offset;
        }

        bool valid_ = false;
        Key board_key_ = 0;
        uint16_t generation_ = 0;
        std::array<uint16_t, static_cast<size_t>(ColorNum) * static_cast<size_t>(SquareNum)> known_generation_{};
        std::array<Bitboard, static_cast<size_t>(ColorNum) * static_cast<size_t>(SquareNum)> effects_{};
        std::array<int8_t, static_cast<size_t>(ColorNum) * static_cast<size_t>(SquareNum)> counts_{};
    };

    inline EffectSetCache& effect_cache() {
        static thread_local EffectSetCache cache;
        return cache;
    }

    inline Bitboard effect_set_at(const Position& pos, const Color c, const Square sq) {
        return effect_cache().get(pos, c, sq);
    }

    inline bool effect_has_at(const Position& pos, const Color c, const Square sq) {
        return effect_set_at(pos, c, sq).isAny();
    }

    inline int effect_count(const Position& pos, const Color c, const Square sq) {
        return effect_cache().count(pos, c, sq);
    }

    inline bool has_multiple_effect_at(const Position& pos, const Color c, const Square sq) {
        return effect_count(pos, c, sq) >= 2;
    }

    inline void do_known_check_move(Position& pos, const Move move, StateInfo& st) {
        const CheckInfo ci(pos);
        pos.doMove(move, st, ci, true);
    }

    bool is_ignored_unpromote_check_variant(const Move move, const Color attacker) {
        if (move.isPromotion()) {
            return false;
        }

        // Match OSL Move::ignoreUnpromote<P>().  A normal pawn push check
        // outside the promotion zone is not an ignored unpromote variant.
        switch (move.pieceTypeFrom()) {
        case Pawn:
            return canPromote(attacker, move.to());
        case Lance:
            return makeRank(move.to()) == (attacker == Black ? Rank2 : Rank8);
        case Bishop:
        case Rook:
            return canPromote(attacker, move.from(), move.to());
        default:
            return false;
        }
    }

    void append_ignored_unpromote_checks(const Position& pos, std::vector<Move>& moves, const Bitboard& open) {
        const Color attacker = pos.turn();
        const size_t base_size = moves.size();
        for (size_t i = 0; i < base_size; ++i) {
            const Move unpromoted = ignored_unpromoted_move(moves[i], attacker);
            // 不成でも直接王手か開き王手になる候補だけを追加する。
            if (unpromoted && (unpromoted_piece_has_effect_to_king(pos, unpromoted, attacker)
                || open.isSet(unpromoted.from()))) {
                moves.push_back(unpromoted);
            }
        }
    }

    class OslPieceNumberState {
    public:
        struct PieceInfo {
            Color owner = ColorNum;
            PieceType ptype = Occupied;
            Square square = SquareNum;
            bool used = false;
        };

        struct Undo {
            Color previous_turn = Black;
            int moving_num = -1;
            PieceInfo moving_before{};
            int captured_num = -1;
            PieceInfo captured_before{};
        };

        static Optional<OslPieceNumberState> from_position(const Position& position) {
            OslPieceNumberState state;
            if (!state.initialize(position)) {
                return null_optional;
            }
            return state;
        }

        // For move ordering, keep the numbered pieces even if the position
        // exceeds a piece type's range. Unnumbered pieces sort last.
        static std::array<int, SquareNum> board_order(const Position& pos) {
            OslPieceNumberState state;
            state.initialize_board(pos);
            for (int& number : state.board_number_) {
                if (number < 0) {
                    number = static_cast<int>(state.pieces_.size());
                }
            }
            return state.board_number_;
        }

        int number_of_square(const Square square) const {
            if (!isInSquare(square)) {
                return -1;
            }
            return board_number_[square];
        }

        const PieceInfo* piece_of_number(const int num) const {
            if (num < 0 || num >= static_cast<int>(pieces_.size()) || !pieces_[num].used) {
                return nullptr;
            }
            return &pieces_[num];
        }

        bool apply_move(const Move move, Undo* undo = nullptr) {
            if (!move.isAny()) {
                return false;
            }
            if (undo) {
                undo->previous_turn = pieces_turn_;
                // Undo を再利用した場合も、捕獲時だけ captured_before を参照する。
                undo->captured_num = -1;
            }
            if (move.isDrop()) {
                const Color owner = pieces_turn_;
                const int num = lowest_stand_piece(owner, move.pieceTypeDropped());
                if (num < 0) {
                    return false;
                }
                if (undo) {
                    undo->moving_num = num;
                    undo->moving_before = pieces_[num];
                }
                pieces_[num].ptype = move.pieceTypeDropped();
                pieces_[num].square = move.to();
                board_number_[move.to()] = num;
                pieces_turn_ = oppositeColor(pieces_turn_);
                return true;
            }

            if (!isInSquare(move.from()) || !isInSquare(move.to())) {
                return false;
            }
            const int num = board_number_[move.from()];
            if (num < 0) {
                return false;
            }
            if (undo) {
                undo->moving_num = num;
                undo->moving_before = pieces_[num];
            }
            const Color owner = pieces_[num].owner;
            if (move.isCapture()) {
                const int captured_num = board_number_[move.to()];
                if (captured_num < 0) {
                    return false;
                }
                if (undo) {
                    undo->captured_num = captured_num;
                    undo->captured_before = pieces_[captured_num];
                }
                pieces_[captured_num].owner = owner;
                pieces_[captured_num].ptype = unpromote_piece_type(pieces_[captured_num].ptype);
                pieces_[captured_num].square = SquareNum;
            }
            board_number_[move.from()] = -1;
            pieces_[num].ptype = move.pieceTypeTo(pieces_[num].ptype);
            pieces_[num].square = move.to();
            board_number_[move.to()] = num;
            pieces_turn_ = oppositeColor(pieces_turn_);
            return true;
        }

        void undo_move(const Undo& undo) {
            pieces_turn_ = undo.previous_turn;
            if (undo.moving_num >= 0) {
                const Square current_square = pieces_[undo.moving_num].square;
                if (isInSquare(current_square)) {
                    board_number_[current_square] = -1;
                }
            }
            if (undo.captured_num >= 0) {
                pieces_[undo.captured_num] = undo.captured_before;
                if (isInSquare(undo.captured_before.square)) {
                    board_number_[undo.captured_before.square] = undo.captured_num;
                }
            }
            if (undo.moving_num >= 0) {
                pieces_[undo.moving_num] = undo.moving_before;
                if (isInSquare(undo.moving_before.square)) {
                    board_number_[undo.moving_before.square] = undo.moving_num;
                }
            }
        }

    private:
        std::array<PieceInfo, kOslPieceCount> pieces_{};
        std::array<int, SquareNum> board_number_{};

        bool set_piece(const Color owner, const Square square, const PieceType ptype) {
            const auto range = osl_piece_number_range(ptype);
            const int begin = range.first;
            const int end = range.second;
            for (int num = begin; num < end; ++num) {
                if (pieces_[num].used) {
                    continue;
                }
                if (ptype == King && num != begin + static_cast<int>(owner)) {
                    continue;
                }
                pieces_[num] = { owner, ptype, square, true };
                if (isInSquare(square)) {
                    board_number_[square] = num;
                }
                return true;
            }
            return false;
        }

        bool initialize_board(const Position& pos) {
            bool complete = true;
            board_number_.fill(-1);
            pieces_turn_ = pos.turn();
            for (int rank = static_cast<int>(Rank1); rank <= static_cast<int>(Rank9); ++rank) {
                for (int file = static_cast<int>(File9); file >= static_cast<int>(File1); --file) {
                    const Square square = makeSquare(static_cast<File>(file), static_cast<Rank>(rank));
                    const Piece piece = pos.piece(square);
                    if (piece == Empty) {
                        continue;
                    }
                    if (!set_piece(pieceToColor(piece), square, pieceToPieceType(piece))) {
                        complete = false;
                    }
                }
            }
            return complete;
        }

        bool initialize(const Position& pos) {
            if (!initialize_board(pos)) {
                return false;
            }
            for (const Color owner : { Black, White }) {
                for (const HandPiece hp : { HRook, HBishop, HGold, HSilver, HKnight, HLance, HPawn }) {
                    const PieceType ptype = handPieceToPieceType(hp);
                    const int count = static_cast<int>(pos.hand(owner).numOf(hp));
                    for (int i = 0; i < count; ++i) {
                        if (!set_piece(owner, SquareNum, ptype)) {
                            return false;
                        }
                    }
                }
            }
            return true;
        }

        int lowest_stand_piece(const Color owner, const PieceType ptype) const {
            const auto range = osl_piece_number_range(ptype);
            const int begin = range.first;
            const int end = range.second;
            for (int num = begin; num < end; ++num) {
                if (pieces_[num].used
                    && pieces_[num].owner == owner
                    && pieces_[num].square == SquareNum
                    && unpromote_piece_type(pieces_[num].ptype) == unpromote_piece_type(ptype)) {
                    return num;
                }
            }
            return -1;
        }

        Color pieces_turn_ = Black;
    };

    Move immediate_mate_move_by_osl_move_candidates(Position& pos, const Color attack_color,
        const Square target_king, const King8RuntimeInfo& king8_info,
        const OslPieceNumberState* current_piece_numbers) {
        Optional<std::array<int, SquareNum>> board_order;
        Optional<Bitboard> pinned_attack;
        const auto try_move = [&](const Move move, const int dir_index) -> Move {
            const auto& effect = check_effect_masks(move.pieceTypeTo(), dir_index).adjacent;
            if (!effect.has_effect || (king8_info.liberty & effect.uncovered) != 0) {
                return Move::moveNone();
            }
            if (!pinned_attack) {
                pinned_attack = pinned_pieces_of(pos, attack_color);
            }
            if (pinned_attack->isSet(move.from())
                && !immediate_same_king_ray(pos.kingSquare(attack_color), move.from(), move.to())) {
                return Move::moveNone();
            }
            if (immediate_opponent_long_effect_follows(pos, attack_color, move)) {
                return Move::moveNone();
            }
            if (!immediate_candidate_preserves_liberty_candidate_effect(
                pos, attack_color, target_king, move, king8_info.liberty_candidate & effect.uncovered)) {
                return Move::moveNone();
            }
            if (immediate_reject_prook_false_positive(pos, attack_color, target_king, move)) {
                return Move::moveNone();
            }
            return move;
        };

        for (unsigned bits = king8_info.move_candidate_mask; bits; bits &= bits - 1) {
            const int dir_index = firstOneFromLSB(bits);
            const auto to = king8_square(target_king, dir_index, attack_color);
            if (!to) {
                continue;
            }
            Bitboard attackers = effect_set_at(pos, attack_color, *to);
            const auto visit_from = [&](const Square from, const auto& visit) -> Move {
                const PieceType type = pieceToPieceType(pos.piece(from));
                if (type == King || type == Empty) {
                    return Move::moveNone();
                }
                if (type >= Pawn && type <= Rook && canPromote(attack_color, from, *to)) {
                    const Move mate = visit(makeCapturePromoteMove(type, from, *to, pos), dir_index);
                    if (mate || type == Pawn || type == Bishop || type == Rook) {
                        return mate;
                    }
                }
                return visit(makeCaptureMove(type, from, *to, pos), dir_index);
            };

            // 移動元が一つなら visit_from の成・不成の順がそのまま探索順になる。
            attackers &= ~pos.bbOf(King, attack_color);
            if (attackers.isOneBit()) {
                const Square from = attackers.constFirstOneFromSQ11();
                if (current_piece_numbers) {
                    const int num = current_piece_numbers->number_of_square(from);
                    const auto* piece = current_piece_numbers->piece_of_number(num);
                    if (!piece || piece->owner != attack_color || piece->square != from) {
                        continue;
                    }
                }
                if (const Move mate = visit_from(from, try_move)) {
                    return mate;
                }
                continue;
            }

            if (current_piece_numbers) {
                // 利きのある駒だけを OSL の駒番号順に調べる。
                static_assert(kOslPieceCount <= 64, "Piece numbers must fit in the mask");
                uint64_t mask = 0;
                Bitboard remaining = attackers;
                while (remaining.isAny()) {
                    const int num = current_piece_numbers->number_of_square(remaining.firstOneFromSQ11());
                    if (num >= 0 && num < kOslPieceCount) {
                        mask |= 1ull << num;
                    }
                }
                for (; mask; mask &= mask - 1) {
                    const int num = firstOneFromLSB(mask);
                    const auto* piece = current_piece_numbers->piece_of_number(num);
                    if (!piece || piece->owner != attack_color
                        || !isInSquare(piece->square) || !attackers.isSet(piece->square)) {
                        continue;
                    }
                    if (const Move mate = visit_from(piece->square, try_move)) {
                        return mate;
                    }
                }
                continue;
            }

            FixedMoveVector<64> candidates;
            const auto collect = [&](const Move move, int) {
                candidates.push_back(move);
                return Move::moveNone();
            };
            while (attackers.isAny()) {
                visit_from(attackers.firstOneFromSQ11(), collect);
            }
            if (candidates.size() > 1 && !board_order) {
                board_order = OslPieceNumberState::board_order(pos);
            }
            const auto less_candidate = [&](const Move lhs, const Move rhs) {
                const int lhs_num = (*board_order)[lhs.from()];
                const int rhs_num = (*board_order)[rhs.from()];
                if (lhs_num != rhs_num) {
                    return lhs_num < rhs_num;
                }
                return lhs.isPromotion() && !rhs.isPromotion();
            };
            for (size_t i = 1; i < candidates.size(); ++i) {
                const Move candidate = candidates[i];
                size_t j = i;
                while (j > 0 && less_candidate(candidate, candidates[j - 1])) {
                    candidates[j] = candidates[j - 1];
                    --j;
                }
                candidates[j] = candidate;
            }
            for (const Move move : candidates) {
                if (const Move mate = try_move(move, dir_index)) {
                    return mate;
                }
            }
        }
        return Move::moveNone();
    }

    struct RawCheckMove {
        Move move;
        DfpnCheckGenerationPhase phase;
        uint8_t subphase;
        int16_t destination;
        int piece_number;

        bool operator<(const RawCheckMove& rhs) const {
            if (phase != rhs.phase) return phase < rhs.phase;
            if (subphase != rhs.subphase) return subphase < rhs.subphase;
            if (piece_number != rhs.piece_number) return piece_number < rhs.piece_number;
            if (destination != rhs.destination) return destination < rhs.destination;
            return move.isPromotion() > rhs.move.isPromotion();
        }
    };

    // 通常探索と固定深さ探索で AddEffectWithEffect の生成順を共有する。
    template <class MoveContainer>
    void generate_raw_check_moves(const Position& pos, const CheckInfo& ci, MoveContainer& moves,
        const OslPieceNumberState* piece_numbers) {
        const Square king = pos.kingSquare(oppositeColor(pos.turn()));
        std::array<RawCheckMove, kMoveBufferSize> ordered;
        size_t count = 0;
        const auto append = [&](const Move move, const Square generator) {
            const auto phase = dfpn_check_move_phase(pos, move, generator);
            const int subphase = dfpn_check_move_subphase(pos, move, phase);
            int piece_number = 0;
            int destination;
            if (move.isDrop()) {
                // 香は玉に近い升から、飛角は各方向の遠い升から打つ。
                const int distance = squareDistance(king, move.to());
                destination = move.pieceTypeDropped() == Lance ? distance : -distance;
            }
            else {
                // 同種の駒の順序には移動・持ち駒の出入りを反映した駒番号を使う。
                piece_number = piece_numbers ? piece_numbers->number_of_square(generator) : -1;
                if (piece_number < 0) {
                    piece_number = osl_piece_iteration_key(pos, generator);
                }
                destination = generator == move.from()
                    ? dfpn_long_check_order(move, phase) : dfpn_open_check_order(pos, king, move);
            }
            assert(count < ordered.size());
            ordered[count++] = { move, phase, static_cast<uint8_t>(subphase), static_cast<int16_t>(destination), piece_number };
        };

        std::array<ExtMove, kMoveBufferSize> buffer;
        const ExtMove* last = generateCheckAllMoves(buffer.data(), pos, ci);
        Square blocker = SquareNum;
        Square pinner = SquareNum;
        for (const ExtMove* it = buffer.data(); it != last; ++it) {
            const Move move = it->move;
            if (move.isDrop()) {
                append(move, SquareNum);
                continue;
            }
            const PieceType type = pieceToPieceType(pos.piece(move.from()));
            if ((type & PTPromote) ? move.isPromotion() : is_ignored_unpromote_check_variant(move, pos.turn())) {
                continue;
            }
            if (!ci.dcBB.isSet(move.from())) {
                append(move, move.from());
                continue;
            }
            // OSL は開き王手を兼ねる桂の王手を桂の生成時にも列挙する。
            if (type == Knight && !move.isPromotion() && knightAttack(pos.turn(), move.to()).isSet(king)) {
                append(move, move.from());
            }
            if (blocker != move.from()) {
                blocker = move.from();
                pinner = dfpn_check_long_pinner(pos, pos.turn(), king, blocker);
            }
            append(move, pinner);
        }
        std::sort(ordered.begin(), ordered.begin() + static_cast<std::ptrdiff_t>(count));
        for (size_t i = 0; i < count; ++i) {
            moves.push_back(ordered[i].move);
        }
    }

    template <class MoveContainer>
    void reorder_osl_numbered_escape_target_moves(
        const OslPieceNumberState* current_piece_numbers,
        MoveContainer& moves) {
        if (!current_piece_numbers || moves.size() < 2) {
            return;
        }

        size_t begin = 0;
        while (begin < moves.size()) {
            const Move first = moves[begin];
            if (first.isDrop() || first.pieceTypeFrom() == King) {
                ++begin;
                continue;
            }

            const Square target = first.to();
            size_t end = begin + 1;
            while (end < moves.size()) {
                const Move move = moves[end];
                if (move.isDrop() || move.pieceTypeFrom() == King || move.to() != target) {
                    break;
                }
                ++end;
            }

            // 同じ駒の成・不成だけなら生成順を維持する。
            if (end - begin > 2 || (end - begin == 2 && first.from() != moves[begin + 1].from())) {
                // 同じ升への応手は少数。駒番号が等しい手は追い越さない。
                for (size_t i = begin + 1; i < end; ++i) {
                    const Move move = moves[i];
                    const int number = current_piece_numbers->number_of_square(move.from());
                    size_t j = i;
                    while (j > begin && number >= 0
                        && current_piece_numbers->number_of_square(moves[j - 1].from()) > number) {
                        moves[j] = moves[j - 1];
                        --j;
                    }
                    moves[j] = move;
                }
            }
            begin = end;
        }
    }

    bool unpromoted_piece_has_effect_to_king(const Position& pos, const Move move, const Color attacker) {
        const Square from = move.to();
        const Square king = pos.kingSquare(oppositeColor(attacker));
        const int file_delta = static_cast<int>(makeFile(king)) - static_cast<int>(makeFile(from));
        const int rank_delta = static_cast<int>(makeRank(king)) - static_cast<int>(makeRank(from));
        switch (move.pieceTypeFrom()) {
        case Pawn:
            return pawnAttack(attacker, from).isSet(king);
        case Lance:
            return file_delta == 0
                && ((attacker == Black && rank_delta < 0) || (attacker == White && rank_delta > 0));
        case Bishop:
            return std::abs(file_delta) == std::abs(rank_delta);
        case Rook:
            return file_delta == 0 || rank_delta == 0;
        default:
            return false;
        }
    }

    bool has_pawn_drop_checkmate(Position& pos, const Color us) {
        if (!pos.hand(us).exists<HPawn>()) {
            return false;
        }
        const Color them = oppositeColor(us);
        const Square king = pos.kingSquare(them);
        constexpr SquareDelta black_pawn_check_delta = DeltaS;
        constexpr SquareDelta white_pawn_check_delta = DeltaN;
        const Rank last_rank = us == Black ? Rank9 : Rank1;
        if (!isInSquare(king) || makeRank(king) == last_rank) {
            return false;
        }
        const Square to = king + (us == Black ? black_pawn_check_delta : white_pawn_check_delta);
        if (!isInSquare(to) || pos.piece(to) != Empty) {
            return false;
        }
        if (pos.bbOf(Pawn, us).andIsAny(squareFileMask(to))) {
            return false;
        }
        return pos.isPawnDropCheckMate(us, to);
    }

    void generate_check_moves(Position& pos, std::vector<Move>& moves,
        const OslPieceNumberState* current_piece_numbers) {
        moves.clear();
        const CheckInfo ci(pos);
        if (pos.inCheck()) {
            std::array<ExtMove, kMoveBufferSize> buffer;
            ExtMove* last = generateOslmateEscapeMoves(buffer.data(), pos, false);
            moves.reserve(static_cast<size_t>(last - buffer.data()));
            for (ExtMove* it = buffer.data(); it != last; ++it) {
                // OSL OslDfPn::generateCheck uses GenerateEscape::generateKingEscape,
                // which includes king moves, captures of the checker, and blocks.
                if (pos.moveGivesCheck(it->move, ci) && pos.moveIsLegal(it->move)) {
                    moves.push_back(it->move);
                }
            }
            reorder_osl_numbered_escape_target_moves(current_piece_numbers, moves);
        }
        else {
            generate_raw_check_moves(pos, ci, moves, current_piece_numbers);
        }
        append_ignored_unpromote_checks(pos, moves, ci.dcBB);
        sort_moves(pos, pos.turn(), moves);
    }

    void append_additional_escapes(Position& pos, std::vector<Move>& moves, const bool delay_node,
        const OslPieceNumberState* current_piece_numbers) {
        std::array<ExtMove, kMoveBufferSize> buffer;
        const ExtMove* last = generateOslmateEscapeMoves(buffer.data(), pos, false);
        FixedMoveVector<kCheckOrEscapeMoveCapacity> others;
        for (const ExtMove* it = buffer.data(); it != last; ++it) {
            others.push_back(it->move);
        }
        reorder_osl_numbered_escape_target_moves(current_piece_numbers, others);
        sort_moves(pos, pos.turn(), others);

        // 簡易生成済みの応手は先頭に残し、追加分だけを生成順に連結する。
        const auto original_size = static_cast<std::ptrdiff_t>(moves.size());
        for (const Move move : others) {
            if (!delay_node && !move.isDrop()) {
                continue;
            }
            const auto original_end = moves.begin() + original_size;
            if (std::find(moves.begin(), original_end, move) == original_end) {
                moves.push_back(move);
            }
        }
    }

    // Return whether the full set of escapes was requested or needed.
    bool generate_escape_moves(Position& pos, std::vector<Move>& moves, const bool need_full_width, const Square last_to,
        const OslPieceNumberState* current_piece_numbers) {
        const bool delay_node = is_delay_escape_node(pos, last_to);
        std::array<ExtMove, kMoveBufferSize> buffer;
        ExtMove* last = generateOslmateEscapeMoves(buffer.data(), pos, true);
        moves.clear();
        moves.reserve(static_cast<size_t>(last - buffer.data()));
        for (ExtMove* it = buffer.data(); it != last; ++it) {
            if (!delay_node || it->move.to() == last_to) {
                moves.push_back(it->move);
            }
        }
        // OSL generateEscape feeds OslDfPn::sort with moves generated in
        // PieceMask::takeOneBit() order.  Recreate that piece-number order
        // before sorting; this is not an additional OSL sort phase.
        reorder_osl_numbered_escape_target_moves(current_piece_numbers, moves);
        sort_moves(pos, pos.turn(), moves);
        if (!need_full_width && !moves.empty()) {
            return false;
        }
        // Without delay filtering, cheap generation omits only alternative drops.
        if (delay_node || std::any_of(moves.begin(), moves.end(), [](Move move) { return move.isDrop(); })) {
            append_additional_escapes(pos, moves, delay_node, current_piece_numbers);
        }
        append_unpromoted_escapes(moves, pos.turn());
        return true;
    }

    bool oracle_traceable(const OracleState& oracle, const Color mover, const Move move) {
        return !move.isDrop() || oracle.stands[mover].exists(move.handPieceDropped()) != 0;
    }

    bool oracle_adjust_move_is_almost_valid(const Position& pos, const Move move) {
        if (!move) {
            return false;
        }
        const Color us = pos.turn();
        if (move.isDrop()) {
            const PieceType pt = move.pieceTypeDropped();
            if (pos.piece(move.to()) != Empty) {
                return false;
            }
            if (!pos.hand(us).exists(pieceTypeToHandPiece(pt))) {
                return false;
            }
            if (pt == Pawn && (pos.bbOf(Pawn, us) & fileMask(makeFile(move.to())))) {
                return false;
            }
            return true;
        }

        const Square from = move.from();
        const Square to = move.to();
        const Piece from_piece = pos.piece(from);
        if (from_piece == Empty || pieceToColor(from_piece) != us) {
            return false;
        }
        const PieceType actual_from_type = pieceToPieceType(from_piece);
        if (move.isPromotion()) {
            if (actual_from_type != move.pieceTypeFrom() || (actual_from_type & PTPromote)
                || !canPromote(us, from, to)) {
                return false;
            }
        }
        else if (actual_from_type != move.pieceTypeTo()) {
            return false;
        }
        const Piece to_piece = pos.piece(to);
        if (to_piece != Empty && pieceToColor(to_piece) == us) {
            return false;
        }
        if (pieceToPieceType(to_piece) != move.cap()) {
            return false;
        }
        Bitboard occupied = pos.occupiedBB();
        if (!Position::attacksFrom(actual_from_type, us, from, occupied).isSet(to)) {
            return false;
        }
        return true;
    }

    Move rebuild_oracle_move(const Position& pos, const Square from, const Square to, const PieceType from_type, const bool promotion) {
        Move move = makeCaptureMove(from_type, from, to, pos);
        if (promotion) {
            move |= promoteFlag();
        }
        return move;
    }

    bool same_long_move_ray(const Square to, const Square oracle_from, const Square candidate_from) {
        const int oracle_file = static_cast<int>(makeFile(oracle_from)) - static_cast<int>(makeFile(to));
        const int oracle_rank = static_cast<int>(makeRank(oracle_from)) - static_cast<int>(makeRank(to));
        const int candidate_file = static_cast<int>(makeFile(candidate_from)) - static_cast<int>(makeFile(to));
        const int candidate_rank = static_cast<int>(makeRank(candidate_from)) - static_cast<int>(makeRank(to));

        const int oracle_file_step = oracle_file == 0 ? 0 : (oracle_file > 0 ? 1 : -1);
        const int oracle_rank_step = oracle_rank == 0 ? 0 : (oracle_rank > 0 ? 1 : -1);
        const int candidate_file_step = candidate_file == 0 ? 0 : (candidate_file > 0 ? 1 : -1);
        const int candidate_rank_step = candidate_rank == 0 ? 0 : (candidate_rank > 0 ? 1 : -1);
        return oracle_file_step == candidate_file_step && oracle_rank_step == candidate_rank_step;
    }

    Move adjust_oracle_attack_move(const Position& pos, const Move oracle_move,
        const OslPieceNumberState* piece_numbers) {
        if (!oracle_move) {
            return Move::moveNone();
        }
        Move adjusted = oracle_move;
        if (!oracle_move.isDrop()) {
            if (pieceToPieceType(pos.piece(oracle_move.to())) == King) {
                return Move::moveNone();
            }

            adjusted = rebuild_oracle_move(pos, oracle_move.from(), oracle_move.to(), oracle_move.pieceTypeFrom(), oracle_move.isPromotion());
            const Piece from_piece = pos.piece(oracle_move.from());
            // OSL の hasLongMove は元の駒種で判定する。香成も移動元の補正対象。
            const PieceType base_type = unpromote_piece_type(oracle_move.pieceTypeTo());
            if (pieceToPieceType(from_piece) != oracle_move.pieceTypeFrom() && isSlider(base_type)) {
                const Color mover = pos.turn();
                const PieceType promoted = static_cast<PieceType>(base_type | PTPromote);
                Bitboard candidates = pos.bbOf(base_type, promoted) & effect_set_at(pos, mover, oracle_move.to());
                Square selected_from = SquareNum;
                int selected_number = -1;
                while (candidates.isAny()) {
                    const Square from = candidates.firstOneFromSQ11();
                    // 飛角は同じ方向を優先し、なければ駒番号順の最後。香は最初の駒を選ぶ。
                    if (base_type != Lance && same_long_move_ray(oracle_move.to(), oracle_move.from(), from)) {
                        selected_from = from;
                        break;
                    }
                    const int number = piece_numbers ? piece_numbers->number_of_square(from) : osl_square_index(from);
                    if (!isInSquare(selected_from) || (base_type == Lance ? number < selected_number : number > selected_number)) {
                        selected_from = from;
                        selected_number = number;
                    }
                }

                if (isInSquare(selected_from)) {
                    const PieceType candidate_type = pieceToPieceType(pos.piece(selected_from));
                    if (candidate_type == oracle_move.pieceTypeFrom()) {
                        adjusted = rebuild_oracle_move(pos, selected_from, oracle_move.to(), candidate_type, oracle_move.isPromotion());
                    }
                    else if (candidate_type == oracle_move.pieceTypeTo()) {
                        adjusted = rebuild_oracle_move(pos, selected_from, oracle_move.to(), candidate_type, false);
                    }
                }
            }
        }

        if (!oracle_adjust_move_is_almost_valid(pos, adjusted)) {
            return Move::moveNone();
        }

        return adjusted;
    }

    bool should_try_fixed_attack(const Position& pos, const DfpnRecord& record, const Color attack_color, const bool is_search_root) {
        if (!kEnableFixedDepthShortcut) {
            return false;
        }
        if (is_search_root) {
            return true;
        }
        if (record.proof_disproof != ProofDisproof::Unknown() || !pos.hand(attack_color).exists<HGold>()) {
            return false;
        }
        const Square king = pos.kingSquare(oppositeColor(attack_color));
        if (!isInSquare(king)) {
            return false;
        }
        const int file = static_cast<int>(makeFile(king)) + 1;
        const int rank = static_cast<int>(makeRank(king)) + 1;
        const int rank_for_black = attack_color == Black ? rank : 10 - rank;
        return file <= 3 || file >= 7 || rank_for_black <= 3;
    }

    // mate_in_1_only: 手数の上限まで攻め方の手が1手しか残っていない場合に、1手詰めだけを調べる
    // 証明に必要な手数の上界を返す。詰みを証明できなければ 0。
    int fixed_attack_after_immediate_test(Position& pos, const Color attack_color, Move& best_move,
        Hand* proof_pieces, OslPieceNumberState* current_piece_numbers, const bool mate_in_1_only) {
        best_move = Move::moveNone();
        // 固定深さ探索では省略した不成の追加や DFPN の区間ソートを行わない。
        FixedMoveVector<kMoveBufferSize> moves;
        const CheckInfo ci(pos);
        generate_raw_check_moves(pos, ci, moves, current_piece_numbers);
        const Hand attack_stand = pos.hand(attack_color);
        for (const Move move : moves) {
            if (mate_in_1_only && move.isDrop() && move.pieceTypeDropped() == Pawn) {
                continue;
            }
            StateInfo st;
            pos.doMove(move, st, ci, pos.moveGivesCheck(move, ci));

            bool mated;
            if (mate_in_1_only) {
                // 3手先は読まず、この王手で受け方の合法手がなくなるか(打ち歩詰めを除く)だけを調べる。
                // 呼び出し元の簡易1手詰め判定は自玉が王手のときに省略されるため、王手を回避しながら詰ます手もここで調べる。
                // 自玉が王手にさらされる手は除く。
                const Square attacker_king = pos.kingSquare(attack_color);
                mated = !(isInSquare(attacker_king) && effect_has_at(pos, oppositeColor(attack_color), attacker_king))
                    && MoveList<LegalAll>(pos).size() == 0;
                // 離れた王手では合駒がないことに依存するため、着手後の局面で証明駒を求める
                if (mated && proof_pieces) {
                    *proof_pieces = proof_pieces_leaf(pos, attack_color, pos.hand(attack_color));
                }
            }
            else {
                OslPieceNumberState::Undo piece_undo;
                const bool applied = current_piece_numbers && current_piece_numbers->apply_move(move, &piece_undo);
                mated = fixed_defense_is_mated(pos, attack_color, proof_pieces, move,
                    applied ? current_piece_numbers : nullptr);
                if (applied) {
                    current_piece_numbers->undo_move(piece_undo);
                }
            }
            pos.undoMove(move);
            if (mated) {
                best_move = move;
                if (proof_pieces) {
                    *proof_pieces = required_pieces_before_move(
                        *proof_pieces, complete_move_for_position(pos, move), attack_stand);
                }
                return mate_in_1_only ? 1 : 3;
            }
        }
        return 0;
    }

    int fixed_attack_depth2_osl(Position& pos, const Color attack_color, Move& best_move,
        Hand& proof_pieces, OslPieceNumberState* current_piece_numbers, const bool mate_in_1_only) {
        if (const Move mate1 = immediate_mate_move_in_1_osl(pos, current_piece_numbers)) {
            best_move = mate1;
            proof_pieces = fixed_attack_leaf_proof_pieces(mate1);
            return 1;
        }
        return fixed_attack_after_immediate_test(pos, attack_color, best_move, &proof_pieces,
            current_piece_numbers, mate_in_1_only);
    }

}

struct OslDfPn::Impl {
    DfpnTable table;
    DfpnPathTable path_table;
    std::atomic<bool> stop{false};

    struct SearchStopped {};
    void check_stop() const {
        if (stop.load(std::memory_order_relaxed)) {
            throw SearchStopped();
        }
    }
    uint32_t max_search_node = std::numeric_limits<uint32_t>::max();
    int max_depth = 1600;
    int64_t draw_ply = INT_MAX;
    size_t hash_growth_limit = growth_limit_from_hash(64);
    Color root_attack_color = Black;
    bool has_search = false;
    struct RootProof {
        OslmateBoardKey key;
        DfpnRecord record;
    };
    Optional<RootProof> root_proof;

    // 循環や証明手の欠落(-1)と区別し、手数上限による打ち切りだけは根まで伝える。
    static constexpr int kPvDepthLimit = -2;
    static constexpr int kPvUnresolved = -3;

    // 再帰先で領域を追加しても、親が参照する応手列を無効にしない。
    std::deque<std::vector<Move>> pv_moves;
    std::vector<StateInfo> pv_states;

    struct PvDepthEntry {
        int depth = 0;
        Move best_move = Move::moveNone();
        Hand black_stand = Hand(0);
    };

    class PvDepthTable {
    public:
        PvDepthTable(bool has_proof, int ply) : root_ply(ply), proven(has_proof) {}
        const int root_ply;
        const bool proven;

        void store(const Key board_index, const uint64_t board_secondary, const Hand black_stand,
            const int depth, const Move best_move) {
            const OslmateBoardKey board_key = make_oslmate_board_key(board_index, board_secondary);
            // 完全一致と優越関係の検索で同じリストを使い、最後に更新した持ち駒を先頭に保つ。
            auto& entries = depth_index_[board_key];
            auto prev = entries.before_begin();
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (it->black_stand == black_stand) {
                    it->depth = depth;
                    it->best_move = best_move;
                    if (it != entries.begin()) {
                        entries.splice_after(entries.before_begin(), entries, prev);
                    }
                    return;
                }
                prev = it;
            }
            entries.push_front({ depth, best_move, black_stand });
        }

        bool find(const Key board_index, const uint64_t board_secondary, const Hand black_stand,
            const int64_t remaining, int& depth, Move& best_move) const {
            const auto it = depth_index_.find(make_oslmate_board_key(board_index, board_secondary));
            if (it == depth_index_.end()) {
                return false;
            }
            for (const PvDepthEntry& entry : it->second) {
                if (entry.black_stand == black_stand) {
                    depth = entry.depth <= remaining ? entry.depth : kPvDepthLimit;
                    best_move = depth < 0 ? Move::moveNone() : entry.best_move;
                    return true;
                }
            }
            return false;
        }

        bool expect_more_depth(const Color attack_color, const Key board_index, const uint64_t board_secondary, const Hand black_stand,
            const int depth) const {
            const auto index_it = depth_index_.find(make_oslmate_board_key(board_index, board_secondary));
            if (index_it == depth_index_.end()) {
                return true;
            }

            for (const PvDepthEntry& entry : index_it->second) {
                if (attack_color == Black) {
                    if (osl_stand_is_superior_or_equal(entry.black_stand, black_stand)) {
                        if (entry.depth >= depth) {
                            return true;
                        }
                    }
                    else if (osl_stand_is_superior_or_equal(black_stand, entry.black_stand)) {
                        if (entry.depth < depth) {
                            return false;
                        }
                    }
                }
                else {
                    if (osl_stand_is_superior_or_equal(entry.black_stand, black_stand)) {
                        if (entry.depth < depth) {
                            return false;
                        }
                    }
                    else if (osl_stand_is_superior_or_equal(black_stand, entry.black_stand)) {
                        if (entry.depth >= depth) {
                            return true;
                        }
                    }
                }
            }
            return true;
        }

    private:
#if CSHOGI_OSL_DFPN_HAS_PMR
        // PV の復元中は削除しないため、終了時に一括で解放する。
        std::pmr::monotonic_buffer_resource pool_;
        std::pmr::unordered_map<OslmateBoardKey, std::pmr::forward_list<PvDepthEntry>, OslmateBoardKeyHash> depth_index_{ &pool_ };
#else
        std::unordered_map<OslmateBoardKey, std::forward_list<PvDepthEntry>, OslmateBoardKeyHash> depth_index_;
#endif
    };

    struct SearchContext {
        std::vector<PathEncoding> path_encodings;
        std::vector<Move> move_history;
        std::vector<PathRecord*> path_records;
        Optional<OslPieceNumberState> piece_numbers;
        std::vector<OslPieceNumberState::Undo> piece_number_undos;
        std::vector<Key> board_index_history;
        std::vector<uint64_t> board_secondary_history;
        std::vector<std::array<Hand, ColorNum>> stand_history;
        struct ActiveNode {
            DfpnRecord& record;
            const std::vector<Move>& moves;
            std::vector<ChildState>* children = nullptr;
            Move moved = Move::moveNone();
            Key board_index = 0;
            uint64_t board_secondary = 0;
            std::array<Hand, ColorNum> stands{ Hand(0), Hand(0) };
            uint32_t proof_limit = ProofDisproof::PROOF_MAX;
        };
        std::vector<ActiveNode> active_nodes;
        std::vector<std::vector<Move>> move_scratch;
        std::vector<std::vector<ChildState>> child_scratch;
#if CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL
        // 子の探索で拡張しても親の CheckInfo を参照できるようにする。
        std::deque<std::optional<CheckInfo>> escape_checks;
#endif
        // ノード上限を超えて応手を展開することがあるため、上限(uint32_t)付近でも溢れないよう64ビットで数える
        uint64_t node_count = 0;
        uint32_t node_limit;
        int64_t max_game_ply;
        Color attack_color;
        PathRecord* returned_path_record = nullptr;

        SearchContext(const Impl& owner, const Position& pos, const uint32_t limit)
            : piece_numbers(OslPieceNumberState::from_position(pos)),
              node_limit(limit),
              max_game_ply(static_cast<int64_t>(pos.gamePly()) + owner.remaining_plies(pos)),
              attack_color(owner.root_attack_color) {
            // 再帰中に参照する作業領域は、ルートと実際に指せる手数分を先に確保する。
            const size_t capacity = static_cast<size_t>(max_game_ply - pos.gamePly()) + 1;
            path_encodings.reserve(capacity);
            move_history.reserve(capacity);
            path_records.reserve(capacity);
            piece_number_undos.reserve(capacity);
            board_index_history.reserve(capacity);
            board_secondary_history.reserve(capacity);
            stand_history.reserve(capacity);
            active_nodes.reserve(capacity);
            move_scratch.reserve(capacity);
            child_scratch.reserve(capacity);

            path_encodings.emplace_back(attack_color);
            const auto keys = make_oslmate_board_key(pos);
            board_index_history.push_back(keys.board_key);
            board_secondary_history.push_back(keys.board_secondary);
            stand_history.push_back(stand_pair(pos));
        }

        // 子局面の履歴は各スコープの終了時に戻る。深さごとの作業領域は次の反復でも使う。
        void restart(const Position& pos, const uint32_t limit) {
            assert(move_history.empty() && path_records.empty() && active_nodes.empty());
            assert(piece_number_undos.empty() && path_encodings.size() == 1);
            assert(board_index_history.size() == 1 && board_secondary_history.size() == 1 && stand_history.size() == 1);
            piece_numbers = OslPieceNumberState::from_position(pos);
            returned_path_record = nullptr;
            node_count = 0;
            node_limit = limit;
        }

        std::vector<Move>& moves_for_current_depth() {
            const size_t depth = move_history.size();
            if (depth >= move_scratch.size()) {
                move_scratch.resize(depth + 1);
                move_scratch.back().reserve(kCheckOrEscapeMoveCapacity);
            }
            return move_scratch[depth];
        }

        std::vector<ChildState>& children_for_current_depth() {
            const size_t depth = move_history.size();
            if (depth >= child_scratch.size()) {
                child_scratch.resize(depth + 1);
                child_scratch.back().reserve(kCheckOrEscapeMoveCapacity);
            }
            return child_scratch[depth];
        }

        void push_child_history(const Move move, const Key board_index, const uint64_t board_secondary,
            const std::array<Hand, ColorNum>& stands) {
            PathEncoding path = path_encodings.back();
            path.pushMove(move);
            if (piece_numbers) {
                piece_number_undos.emplace_back();
                if (!piece_numbers->apply_move(move, &piece_number_undos.back())) {
                    piece_numbers.reset();
                    piece_number_undos.clear();
                }
            }
            move_history.push_back(move);
            path_encodings.push_back(path);
            board_index_history.push_back(board_index);
            board_secondary_history.push_back(board_secondary);
            stand_history.push_back(stands);
        }

        void pop_child_history() {
            assert(!move_history.empty() && path_encodings.size() == move_history.size() + 1);
            if (piece_numbers) {
                assert(piece_number_undos.size() == move_history.size());
                piece_numbers->undo_move(piece_number_undos.back());
                piece_number_undos.pop_back();
            }
            move_history.pop_back();
            stand_history.pop_back();
            board_secondary_history.pop_back();
            board_index_history.pop_back();
            path_encodings.pop_back();
        }
    };

    struct ChildMoveScope {
        Position& pos;
        SearchContext& ctx;
        Move move;
        StateInfo state;

        ChildMoveScope(Position& position, SearchContext& context, const Move m,
            const Key board_index, const uint64_t board_secondary, const std::array<Hand, ColorNum>& stands,
            const bool known_check = false)
            : pos(position), ctx(context), move(m) {
            if (known_check) {
                do_known_check_move(pos, move, state);
            }
            else {
                pos.doMove(move, state);
            }
            ctx.push_child_history(move, board_index, board_secondary, stands);
        }

        ChildMoveScope(Position& position, SearchContext& context, const ChildState& child, const bool known_check = false)
            : ChildMoveScope(position, context, child.move, child.board_index, child.board_secondary, child.stands, known_check) {}

        ChildMoveScope(const ChildMoveScope&) = delete;
        ChildMoveScope& operator=(const ChildMoveScope&) = delete;

        ~ChildMoveScope() {
            ctx.pop_child_history();
            pos.undoMove(move);
        }
    };

    struct PathRecordScope {
        std::vector<PathRecord*>& records;

        PathRecordScope(SearchContext& ctx, PathRecord* record) : records(ctx.path_records) {
            records.push_back(record);
        }
        PathRecordScope(const PathRecordScope&) = delete;
        PathRecordScope& operator=(const PathRecordScope&) = delete;
        ~PathRecordScope() { records.pop_back(); }
    };

    struct ReturnPathRecordScope {
        SearchContext& ctx;
        PathRecord* path_record;

        ~ReturnPathRecordScope() {
            ctx.returned_path_record = path_record;
        }
    };

    struct ActiveNodeScope {
        SearchContext& ctx;

        ActiveNodeScope(SearchContext& context, DfpnRecord& record, const std::vector<Move>& moves,
            const uint32_t proof_limit = ProofDisproof::PROOF_MAX)
            : ctx(context) {
            SearchContext::ActiveNode active_node{ record, moves };
            active_node.moved = ctx.move_history.empty() ? Move::moveNone() : ctx.move_history.back();
            active_node.board_index = ctx.board_index_history.back();
            active_node.board_secondary = ctx.board_secondary_history.back();
            active_node.stands = ctx.stand_history.back();
            active_node.proof_limit = proof_limit;
            ctx.active_nodes.push_back(std::move(active_node));
        }

        std::vector<ChildState>& prepare_children() {
            auto& node = ctx.active_nodes.back();
            auto& children = ctx.children_for_current_depth();
            // 各手の reset_for_move と、未解決手の probe_child で必要なフィールドを上書きする。
            children.resize(node.moves.size());
            node.children = &children;
            return children;
        }

        ~ActiveNodeScope() {
            ctx.active_nodes.pop_back();
        }
    };

    static size_t growth_limit_from_hash(const uint64_t hash_mb) {
        constexpr uint64_t bytes_per_mb = 1024ull * 1024;
        if (hash_mb > std::numeric_limits<uint64_t>::max() / bytes_per_mb) {
            throw std::length_error("DFPN hash size exceeds the byte range");
        }
        const uint64_t entries = std::max<uint64_t>(1, hash_mb) * bytes_per_mb / kOslmateHashGrowthUnitSize;
        // 置換表の reserve で追加する余裕分も size_t に収まる必要がある。
        if (entries + entries / 128 + 1 > std::numeric_limits<size_t>::max()) {
            throw std::length_error("DFPN hash table exceeds the entry limit");
        }
        return static_cast<size_t>(entries);
    }

    void run_gc_if_needed(SearchContext& ctx) {
        if (max_depth <= kEnableGCDepth) {
            return;
        }
        table.run_gc_if_needed();
        if (path_table.needs_gc(table.growth_limit())) {
            const size_t removed_path = path_table.run_gc();
            if (removed_path > 0) {
                for (SearchContext::ActiveNode& active : ctx.active_nodes) {
                    if (!active.children) {
                        continue;
                    }
                    for (ChildState& child : *active.children) {
                        child.path_record = nullptr;
                    }
                }
            }
        }
    }

    // 探索と読み筋の復元で同じ手数制限を使う。減算は64ビットで行う。
    int remaining_plies(const Position& pos) const {
        return static_cast<int>(std::clamp<int64_t>(draw_ply - pos.gamePly(), 0, max_depth));
    }

    DfpnRecord probe_for_output(const Position& pos, const OslmateBoardKey& key, const Color attacker) const {
        const auto stands = stand_pair(pos);
        const int64_t remaining = draw_ply - pos.gamePly();
        // OSL の hasCheckmateMove はルートで確定した初手を返す。置換表を引き直すと
        // 持ち駒が異なる局面の証明が先に見つかり、初手や読み筋が変わることがある。
        if (root_proof && root_proof->key == key && root_proof->record.stands == stands
            && root_proof->record.proof_plies <= remaining) {
            return root_proof->record;
        }
        return table.probe(key, stands, attacker, remaining);
    }

    bool has_pv_proof(const Position& pos, const OslmateBoardKey& keys) const {
        return max_depth >= 3 && probe_for_output(pos, keys, root_attack_color)
            .proof_disproof.isCheckmateSuccess();
    }


    bool osl_tree_depth_limit_reached(const SearchContext& ctx) const {
        const size_t tree_depth = std::max({
            ctx.move_history.size(),
            ctx.active_nodes.size(),
            ctx.path_records.size(),
        });
        return tree_depth + 2 >= static_cast<size_t>(max_depth);
    }

    static bool try_fixed_attack(Position& pos, SearchContext& ctx, DfpnRecord& record) {
        Move best_move;
        Hand proof_pieces;
        // 3手目が手数の上限を超える場合は1手詰めだけを調べる。
        const bool mate_in_1_only = static_cast<int64_t>(pos.gamePly()) + 2 >= ctx.max_game_ply;
        const int proof_plies = fixed_attack_depth2_osl(pos, ctx.attack_color, best_move, proof_pieces,
            ctx.piece_numbers ? &*ctx.piece_numbers : nullptr, mate_in_1_only);
        ++ctx.node_count;
        if (!proof_plies) {
            return false;
        }

        record.proof_disproof = ProofDisproof::Checkmate();
        record.best_move = best_move;
        record.proof_plies = proof_plies;
        record.node_count = saturate_sum(static_cast<uint64_t>(record.node_count) + 1, UINT32_MAX);
        record.proof_pieces_set = ProofPiecesType::Unset;
        record.setProofPieces(proof_pieces);
        return true;
    }

    void probe_child(const SearchContext& ctx, const Position& pos, const Move move, ChildState& child) const {
        const Color mover = pos.turn();
        const auto keys = board_keys_after_move(
            ctx.board_index_history.back(), ctx.board_secondary_history.back(), mover, move);
        child.board_index = keys.board_key;
        child.board_secondary = keys.board_secondary;
        child.stands = stand_pair_after_move(ctx.stand_history.back(), mover, move);
        copy_record_to_child(child, table.probe(keys, child.stands, ctx.attack_color, draw_ply - pos.gamePly() - 1));
    }

    static bool try_fixed_escape(Position& pos, SearchContext& ctx, ChildState& child, const CheckInfo*& ci) {
#if CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL
        if (!ci) {
            const size_t depth = ctx.move_history.size() / 2;
            if (ctx.escape_checks.size() <= depth) {
                ctx.escape_checks.resize(depth + 1);
            }
            ci = &ctx.escape_checks[depth].emplace(pos);
        }
#endif
        OslPieceNumberState::Undo undo;
        const bool applied = ctx.piece_numbers && ctx.piece_numbers->apply_move(child.move, &undo);
        StateInfo st;
#if CSHOGI_OSL_DFPN_HAS_STD_OPTIONAL
        pos.doMove(child.move, st, *ci, pos.moveGivesCheck(child.move, *ci));
#else
        pos.doMove(child.move, st);
#endif
        assert(make_oslmate_board_key(child.board_index, child.board_secondary) == make_oslmate_board_key(pos));
        child.pdp = fixed_escape_by_move_zero(pos, ctx.attack_color, child.best_reply, child.proof_pieces,
            applied ? &*ctx.piece_numbers : nullptr);
        pos.undoMove(child.move);
        assert(make_oslmate_board_key(pos) == make_oslmate_board_key(
            ctx.board_index_history.back(), ctx.board_secondary_history.back()));
        if (applied) {
            ctx.piece_numbers->undo_move(undo);
        }
        ++ctx.node_count;
        if (!child.pdp.isCheckmateSuccess()) {
            return false;
        }
        child.proof_pieces_type = ProofPiecesType::Proof;
        child.proof_plies = 1;
        return true;
    }

    DfpnRecord find_proof_oracle(const OracleState& oracle, const Color attack_color, const Move last_move) {
        return table.findProofOracle(oracle.board_index, oracle.board_secondary, oracle.stands, attack_color, last_move);
    }

    PathRecord* path_state(const SearchContext& ctx, const Position& pos, const int depth, DfpnPathTable::LoopToDominance& loop) {
        return path_table.allocate(
            ctx.board_index_history.back(), ctx.board_secondary_history.back(), pos.hand(Black), ctx.attack_color, depth, loop);
    }

    void commit_record(const Position& pos, const Key board_index,
        const uint64_t board_secondary, DfpnRecord& src) {
        table.store_oslmate(board_index, board_secondary, stand_pair(pos), src);
    }

    ProofDisproof attack(Position& pos, SearchContext& ctx, Threshold threshold, DfpnRecord* out_exact = nullptr);
    ProofDisproof defense(Position& pos, SearchContext& ctx, Threshold threshold, DfpnRecord* out_exact = nullptr);
    void proof_oracle_attack(Position& pos, const OracleState& oracle, SearchContext& ctx, int proof_limit,
        DfpnRecord& out_record);
    void proof_oracle_defense(Position& pos, const OracleState& oracle, SearchContext& ctx,
        int proof_limit, DfpnRecord& out_record);
    void simulate_oracle_child(Position& pos, SearchContext& ctx, const OracleState& oracle,
        int proof_limit, ChildState& child);
    void blocking_simulation(Position& pos, SearchContext& ctx, int proof_limit, DfpnRecord& exact_record,
        std::vector<ChildState>& children, size_t oracle_index);
    void grand_parent_simulation(Position& pos, SearchContext& ctx, ChildState& child);
    void store_dag_child(SearchContext& ctx, const ChildState& child, Color turn);
    void find_child_dag_source(SearchContext& ctx, ChildState& child, Color turn);
    void find_dag_source(const Position& pos, SearchContext& ctx, DfpnRecord& terminal_record);
    void find_dag_source(Key terminal_board_index, uint64_t terminal_board_secondary,
        const std::array<Hand, ColorNum>& terminal_stands, Color terminal_turn,
        SearchContext& ctx, Move last_move, bool& dag_terminal, size_t offset);
    int pv_attack(Position& pos, PvDepthTable& pv_table, Move& best_move, int remaining,
        Key board_index, uint64_t board_secondary, OslPieceNumberState* piece_numbers);
    int pv_defense(Position& pos, PvDepthTable& pv_table, Move& best_move, int remaining,
        Key board_index, uint64_t board_secondary, OslPieceNumberState* piece_numbers);
    void retrieve_pv(Position& pos, OslmateBoardKey keys, bool attack_node, bool proven, std::vector<u32>& pv);
};

void OslDfPn::Impl::store_dag_child(SearchContext& ctx, const ChildState& child, const Color turn) {
    if (std::max(child.pdp.proof, child.pdp.disproof) < kDagFindThreshold
        || !is_osl_normal_move(child.last_move) || child.last_move == child.move) {
        return;
    }
    DfpnRecord record(child.stands);
    copy_child_to_record(record, child);
    find_dag_source(child.board_index, child.board_secondary, child.stands, turn,
        ctx, record.last_move, record.dag_terminal, 0);
    record.last_move = child.move;
    table.store_oslmate(child.board_index, child.board_secondary, child.stands, record);
}

void OslDfPn::Impl::find_child_dag_source(SearchContext& ctx, ChildState& child, const Color turn) {
    if (!child.pdp.isFinal() && is_osl_normal_move(child.last_move) && child.last_move != child.move
        && std::max(child.pdp.proof, child.pdp.disproof) >= kChildDagFindThreshold) {
        find_dag_source(child.board_index, child.board_secondary, child.stands, turn,
            ctx, child.last_move, child.dag_terminal, 0);
    }
}

void OslDfPn::Impl::find_dag_source(const Position& pos, SearchContext& ctx, DfpnRecord& terminal_record) {
    find_dag_source(ctx.board_index_history.back(), ctx.board_secondary_history.back(),
        ctx.stand_history.back(), pos.turn(), ctx, terminal_record.last_move, terminal_record.dag_terminal, 1);
}

void OslDfPn::Impl::find_dag_source(const Key terminal_board_index, const uint64_t terminal_board_secondary,
    const std::array<Hand, ColorNum>& terminal_stands, const Color terminal_turn,
    SearchContext& ctx, Move last_move, bool& dag_terminal, const size_t offset) {
    const int active_depth = static_cast<int>(ctx.active_nodes.size()) - 1;
    const int first_ancestor = active_depth - 4;
    if (!kEnableNagaiDagTest || first_ancestor < 0) {
        return;
    }
    Key current_board_index = terminal_board_index;
    uint64_t current_board_secondary = terminal_board_secondary;
    // OSL starts DAG backtracking from the child HashKey and child white stand
    // passed by the caller, not from the probed DfpnRecord::stands.
    std::array<Hand, ColorNum> current_stands = terminal_stands;
    Color current_turn = terminal_turn;
    const size_t dag_limit = std::min(
        kMaxDagTraceDepth,
        static_cast<size_t>(max_depth));
    for (size_t d = offset; d < dag_limit; ++d) {
        if (!is_osl_normal_move(last_move)) {
            return;
        }
        const Color mover = oppositeColor(current_turn);
        const OracleState parent_state = oracle_state_before_move(
            current_board_index, current_board_secondary, current_stands, last_move, mover);
        for (int i = first_ancestor - static_cast<int>(d % 2); i >= 0; i -= 2) {
            SearchContext::ActiveNode& ancestor_node = ctx.active_nodes[static_cast<size_t>(i)];
            const Move path_move = ctx.active_nodes[static_cast<size_t>(i + 1)].moved;
            // OSL findDagSource matches `parent_key == node.hash_key`.
            // HashKey equality includes board 96-bit and the black stand.
            // The white stand is used for table probing while backtracking,
            // but it is not part of HashKey equality.
            if (ancestor_node.board_index != parent_state.board_index
                || ancestor_node.board_secondary != parent_state.board_secondary
                || ancestor_node.stands[Black] != parent_state.stands[Black]) {
                continue;
            }

            DfpnRecord& ancestor_record = ancestor_node.record;
            const auto& ancestor_moves = ancestor_node.moves;
            for (size_t m = 0; m < std::min<size_t>(ancestor_moves.size(), 64); ++m) {
                if (ancestor_moves[m] == path_move || ancestor_moves[m] == last_move) {
                    ancestor_record.dag_moves |= child_bit(m);
                }
            }
            dag_terminal = true;
            return;
        }

        current_board_index = parent_state.board_index;
        current_board_secondary = parent_state.board_secondary;
        current_stands = parent_state.stands;
        current_turn = mover;
        last_move = table.probe({ current_board_index, current_board_secondary }, current_stands, ctx.attack_color).last_move;
    }
}

ProofDisproof OslDfPn::Impl::attack(Position& pos, SearchContext& ctx, Threshold threshold, DfpnRecord* out_exact) {
    check_stop();
    if (pos.gamePly() >= ctx.max_game_ply || osl_tree_depth_limit_reached(ctx)) {
        throw DepthLimitReached();
    }

    const PathEncoding current_path = ctx.path_encodings.back();

    const int my_distance = ctx.path_records.empty()
        ? static_cast<int>(ctx.move_history.size())
        : ctx.path_records.back()->distance + 1;
    DfpnPathTable::LoopToDominance loop = DfpnPathTable::LoopToDominance::NoLoop;
    PathRecord* path_record = path_state(ctx, pos, my_distance, loop);
    ReturnPathRecordScope return_path_record_scope{ ctx, path_record };
    VisitLock visit_lock(path_record);
    if (loop == DfpnPathTable::LoopToDominance::BadAttackLoop) {
        return mark_initial_loop(path_record, current_path, out_exact);
    }
    PathRecordScope path_record_scope(ctx, path_record);

    const uint64_t node_count_org = ctx.node_count;
    ++ctx.node_count;

    const Key current_board_index = ctx.board_index_history.back();
    const uint64_t current_secondary = ctx.board_secondary_history.back();
    const std::array<Hand, ColorNum> current_stands = ctx.stand_history.back();
    DfpnRecord exact_record = table.probe({ current_board_index, current_secondary }, current_stands,
        ctx.attack_color, draw_ply - pos.gamePly());
    const bool is_root = ctx.move_history.empty();
    if (exact_record.proof_disproof.isFinal()
        || (is_root && ctx.node_limit <= 50 && exact_record.node_count >= ctx.node_limit)) {
        store_out_exact(out_exact, exact_record);
        return exact_record.proof_disproof;
    }
    exact_record.stands = current_stands;
    const Move current_parent_move = is_root ? Move::moveNone() : ctx.move_history.back();
    const Move recorded_last_move = exact_record.last_move;

    // OSL checks one-ply mates after evasions (CHECKMATE_D2), and uses
    // CHECKMATE_A3_GOLD at the root and selected gold-in-hand positions.
    if (should_try_fixed_attack(pos, exact_record, ctx.attack_color, is_root)
        && try_fixed_attack(pos, ctx, exact_record)) {
        exact_record.last_move = current_parent_move;
        commit_record(pos, current_board_index, current_secondary, exact_record);
        store_out_exact(out_exact, exact_record);
        return exact_record.proof_disproof;
    }

    exact_record.proof_pieces_set = ProofPiecesType::Unset;
    run_gc_if_needed(ctx);

    std::vector<Move>& moves = ctx.moves_for_current_depth();
    generate_check_moves(pos, moves, ctx.piece_numbers ? &*ctx.piece_numbers : nullptr);
    if (moves.empty()) {
        exact_record.proof_disproof = !pos.inCheck() && has_pawn_drop_checkmate(pos, pos.turn())
            ? ProofDisproof::PawnCheckmate()
            : ProofDisproof::NoCheckmate();
        exact_record.setDisproofPieces(disproof_pieces_leaf(pos, ctx.attack_color, exact_record.stands[oppositeColor(ctx.attack_color)]));
        store_out_exact(out_exact, exact_record);
        return exact_record.proof_disproof;
    }
    ActiveNodeScope active_node(ctx, exact_record, moves);
    const Square defender_king = pos.kingSquare(oppositeColor(ctx.attack_color));
    const King8RuntimeInfo king8_info = reset_edge_from_liberty_runtime(king8_runtime_info_at(pos, ctx.attack_color));
    auto& children = active_node.prepare_children();
    uint32_t sum_frontier_proof = 0;
    uint32_t frontier_count = 0;
    for (size_t i = 0; i < moves.size(); ++i) {
        ChildState& child = children[i];
        child.reset_for_move(moves[i]);
        if (exact_record.solved & child_bit(i)) {
            continue;
        }
        probe_child(ctx, pos, child.move, child);
        const bool estimate_child = child.pdp == ProofDisproof::Unknown();
        if (estimate_child || (!child.move.isCapture() && !child.pdp.isFinal())) {
            const int attack_support = effect_count(pos, ctx.attack_color, child.move.to()) + (child.move.isDrop() ? 1 : 0);
            const int defense_support = effect_count(pos, oppositeColor(ctx.attack_color), child.move.to());
            if (!child.move.isCapture()) {
                child.proof_cost = static_cast<int8_t>(attack_proof_cost_with_support(
                    pos, child.move, attack_support, defense_support));
            }
            if (estimate_child) {
                child.pdp = estimate_attack_pdp_with_support(
                    pos, ctx.attack_color, king8_info, child.move, attack_support, defense_support);
            }
        }
        const bool pawn_drop_no_escape_child = is_pawn_drop_no_escape(child.move, child.pdp);
        if (pawn_drop_no_escape_child) {
            child.pdp = ProofDisproof::PawnCheckmate();
            exact_record.solved |= child_bit(i);
            exact_record.min_pdp = std::min(exact_record.min_pdp, ProofDisproof::PAWN_CHECK_MATE_PROOF);
        }
        if (child.pdp.isCheckmateFail() && !pawn_drop_no_escape_child) {
            set_no_checkmate_child_in_attack(exact_record, child, i);
        }
        else if (child.pdp.isCheckmateSuccess()) {
            exact_record.proof_disproof = child.pdp;
            exact_record.proof_plies = child.proof_plies + 1;
            exact_record.best_move = child.move;
            exact_record.last_move = current_parent_move;
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            exact_record.setProofPieces(required_pieces_before_move(
                child.proof_pieces,
                child.move, exact_record.stands[ctx.attack_color]));
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            set_path_node_count(path_record, 0);
            return exact_record.proof_disproof;
        }
        else if (child.node_count == 0) {
            ++frontier_count;
            sum_frontier_proof += child.pdp.proof;
        }
        else {
            find_child_dag_source(ctx, child, oppositeColor(ctx.attack_color));
        }
        if (!child.pdp.isFinal()) {
            child.path_record = path_table.probe(child.board_index, child.board_secondary, child.stands[Black]);
        }
    }
    // OSL defines PROOF_AVERAGE in dfpn.cc, so the widening adjustment uses
    // the average proof of frontier children.
    // OSL updates last_move after child probing/DAG2 setup and before the main loop.
    exact_record.last_move = current_parent_move;
    const uint32_t proof_average = frontier_count ? sum_frontier_proof / frontier_count : 1;
    for (bool first_iteration = true;; first_iteration = false) {
        uint32_t min_proof = exact_record.min_pdp;
        uint32_t second_proof = exact_record.min_pdp;
        uint64_t sum_disproof = 0;
        uint64_t max_disproof_dag = 0;
        std::array<uint64_t, static_cast<size_t>(LongDropClass::None)> max_drop_disproof{};
        int max_children_depth = 0;
        size_t next_index = moves.size();

        for (size_t i = 0; i < children.size(); ++i) {
            if (exact_record.solved & child_bit(i)) {
                continue;
            }
            if (i > 0
                && min_proof < ProofDisproof::PROOF_LIMIT
                && moves[i].fromAndTo() == moves[i - 1].fromAndTo()
                && !moves[i].isDrop()) {
                exact_record.dag_moves |= child_bit(i) | child_bit(i - 1);
                if (threshold.proof < kNoPromoteIgnoreProofThreshold
                    && threshold.disproof < kNoPromoteIgnoreDisproofThreshold) {
                    continue;
                }
            }
            ProofDisproof child = children[i].pdp;
            if (child_is_loop(children[i], current_path)) {
                child = ProofDisproof::LoopDetection();
                children[i].pdp = child;
            }
            else if (children[i].path_record && !child.isFinal()) {
                max_children_depth = std::max(max_children_depth, children[i].path_record->distance);
            }
            else if (!children[i].path_record && path_record) {
                max_children_depth = path_record->distance + 1;
            }
            uint64_t child_proof = child.proof;
            const uint32_t child_disproof = child.disproof;
            if (child_proof != 0 && child_disproof != 0) {
                child_proof += children[i].proof_cost;
            }
            uint64_t disproof = child_disproof;
            if (children[i].path_record && !child.isFinal()) {
                if (kEnableNagaiDagTest && (exact_record.dag_moves & child_bit(i)) != 0) {
                    max_disproof_dag = std::max(max_disproof_dag, disproof);
                    disproof = 0;
                }
                else {
                    const LongDropClass long_drop_class = long_drop_attack_class(pos, ctx.attack_color, moves[i], defender_king);
                    if (long_drop_class != LongDropClass::None) {
                        auto& maximum = max_drop_disproof[static_cast<size_t>(long_drop_class)];
                        maximum = std::max(maximum, disproof);
                        disproof = kLongDropCount;
                    }
                }
            }

            if (child_proof < min_proof
                || (child_proof == min_proof
                    && disproof != 0
                    && (next_index == moves.size() || disproof < children[next_index].pdp.disproof))) {
                second_proof = min_proof;
                min_proof = static_cast<uint32_t>(child_proof);
                next_index = i;
            }
            else if (child_proof < second_proof) {
                second_proof = static_cast<uint32_t>(child_proof);
            }

            sum_disproof += disproof;
        }

        sum_disproof += max_disproof_dag;
        // Each class contributes its maximum plus the delay for all other drops.
        for (const uint64_t maximum : max_drop_disproof) {
            if (maximum != 0) {
                sum_disproof += maximum - kLongDropCount;
            }
        }
        if (path_record && path_record->distance >= max_children_depth) {
            path_record->distance = max_children_depth - 1;
        }
        if (kEnableKishimotoWidenThreshold
            && first_iteration
            && sum_disproof >= threshold.disproof
            && sum_disproof > kIgnoreUpwardDisproofThreshold) {
            threshold.disproof = static_cast<uint32_t>(sum_disproof + 1);
        }
        sum_disproof = adjust_proof_sum(sum_disproof, min_proof, kRootDisproofTolerance);
        ProofDisproof result{ min_proof, static_cast<uint32_t>(sum_disproof) };
        const bool node_limit_reached = ctx.node_count + min_proof >= ctx.node_limit;
        if (next_index == moves.size()
            || min_proof >= threshold.proof
            || sum_disproof >= threshold.disproof
            || node_limit_reached)
        {
            exact_record.proof_disproof = result;
            if (result.isLoopDetection()) {
                exact_record.proof_disproof = ProofDisproof::Unknown();
                accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
                commit_record(pos, current_board_index, current_secondary, exact_record);
                store_out_exact(out_exact, exact_record);
                set_path_node_count(path_record, exact_record.node_count);
                return mark_loop(path_record, current_path);
            }
            if (result.isCheckmateFail()) {
                Hand pieces = exact_record.proof_pieces_candidate;
                add_monopolized_pieces(pos.hand(ctx.attack_color),
                    exact_record.stands[oppositeColor(ctx.attack_color)], pieces);
                exact_record.setDisproofPieces(pieces);
            }
            else if (!result.isFinal()) {
                if (is_osl_normal_move(recorded_last_move)
                    && recorded_last_move != current_parent_move
                    && std::max(result.proof, result.disproof) >= kDagFindThreshold) {
                    find_dag_source(pos, ctx, exact_record);
                }
                if (next_index < children.size()) {
                    store_dag_child(ctx, children[next_index], oppositeColor(ctx.attack_color));
                }
            }
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            set_path_node_count(path_record, exact_record.node_count);
            return result;
        }

        exact_record.best_move = moves[next_index];

        const Threshold child_threshold{
            oslmate_attack_child_proof_threshold(
                threshold.proof,
                second_proof,
                proof_average,
                static_cast<uint32_t>(children[next_index].proof_cost)),
            oslmate_child_sum_threshold(
                threshold.disproof,
                sum_disproof,
                children[next_index].pdp.disproof),
        };
        bool pawn_drop_no_escape_child = false;
        {
            ChildMoveScope child_move(pos, ctx, children[next_index], true);
            DfpnRecord child_exact(children[next_index].stands);
            defense(pos, ctx, child_threshold, &child_exact);
            pawn_drop_no_escape_child = is_pawn_drop_no_escape(moves[next_index], child_exact.proof_disproof);
            // OSL uses next.record from the recursive node directly, not the threshold return value.
            copy_record_to_child(children[next_index], child_exact);
            if (pawn_drop_no_escape_child) {
                children[next_index].pdp = ProofDisproof::PawnCheckmate();
            }
            children[next_index].path_record = ctx.returned_path_record;
        }
        if (children[next_index].pdp.isCheckmateSuccess()) {
            result = children[next_index].pdp;
            exact_record.proof_disproof = result;
            exact_record.proof_plies = children[next_index].proof_plies + 1;
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            exact_record.setProofPieces(required_pieces_before_move(
                children[next_index].proof_pieces,
                complete_move_for_position(pos, moves[next_index]), exact_record.stands[ctx.attack_color]));
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            set_path_node_count(path_record, 0);
            return result;
        }
        else if (children[next_index].pdp.isCheckmateFail()
            && !children[next_index].pdp.isLoopDetection()
            && !pawn_drop_no_escape_child) {
            set_no_checkmate_child_in_attack(exact_record, children[next_index], next_index);
        }

        min_proof = std::min(second_proof, children[next_index].pdp.proof);
        if (min_proof < ProofDisproof::PROOF_LIMIT
            && ctx.node_count + min_proof >= ctx.node_limit) {
            result.proof = min_proof;
            exact_record.proof_disproof = result;
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            set_path_node_count(path_record, exact_record.node_count);
            return result;
        }
    }
}

ProofDisproof OslDfPn::Impl::defense(Position& pos, SearchContext& ctx, Threshold threshold, DfpnRecord* out_exact) {
    check_stop();
    if (pos.gamePly() >= ctx.max_game_ply) {
        throw DepthLimitReached();
    }
    const PathEncoding current_path = ctx.path_encodings.back();

    const int my_distance = ctx.path_records.empty()
        ? static_cast<int>(ctx.move_history.size())
        : ctx.path_records.back()->distance + 1;
    DfpnPathTable::LoopToDominance loop = DfpnPathTable::LoopToDominance::NoLoop;
    PathRecord* path_record = path_state(ctx, pos, my_distance, loop);
    ReturnPathRecordScope return_path_record_scope{ ctx, path_record };
    VisitLock visit_lock(path_record);
    if (loop == DfpnPathTable::LoopToDominance::BadAttackLoop) {
        return mark_initial_loop(path_record, current_path, out_exact);
    }
    PathRecordScope path_record_scope(ctx, path_record);

    const uint64_t node_count_org = ctx.node_count;
    ++ctx.node_count;
    if (!pos.inCheck()) {
        if (out_exact) {
            DfpnRecord current(pos);
            current.proof_disproof = ProofDisproof::NoCheckmate();
            *out_exact = current;
        }
        return ProofDisproof::NoCheckmate();
    }

    const Key current_board_index = ctx.board_index_history.back();
    const uint64_t current_secondary = ctx.board_secondary_history.back();
    const std::array<Hand, ColorNum> current_stands = ctx.stand_history.back();
    DfpnRecord exact_record = table.probe({ current_board_index, current_secondary }, current_stands,
        ctx.attack_color, draw_ply - pos.gamePly());
    if (exact_record.proof_disproof.isFinal()) {
        store_out_exact(out_exact, exact_record);
        return exact_record.proof_disproof;
    }
    exact_record.stands = current_stands;
    const Move current_parent_move = ctx.move_history.empty() ? Move::moveNone() : ctx.move_history.back();
    exact_record.proof_pieces_set = ProofPiecesType::Unset;

    Optional<bool> simulation_suitable;
    const Square delayed_to = update_delayed_to(pos, ctx.move_history, exact_record, &simulation_suitable);
    std::vector<Move>& moves = ctx.moves_for_current_depth();
    const bool full_width = generate_escape_moves(pos, moves, exact_record.need_full_width != 0, delayed_to,
        ctx.piece_numbers ? &*ctx.piece_numbers : nullptr);
    if (full_width && exact_record.need_full_width == 0) {
        exact_record.need_full_width = 1;
    }
    if (moves.empty()) {
        exact_record.proof_disproof = ProofDisproof::NoEscape();
        exact_record.setProofPieces(proof_pieces_leaf(pos, ctx.attack_color, exact_record.stands[ctx.attack_color]));
        store_out_exact(out_exact, exact_record);
        return ProofDisproof::NoEscape();
    }
    ActiveNodeScope active_node(ctx, exact_record, moves, threshold.proof);
    auto& children = active_node.prepare_children();
    const CheckInfo* escape_ci = nullptr;
    uint32_t sum_frontier_disproof = 0;
    uint32_t frontier_count = 0;
    for (size_t i = 0; i < moves.size(); ++i) {
        ChildState& child = children[i];
        child.reset_for_move(moves[i]);
        if (exact_record.solved & child_bit(i)) {
            continue;
        }
        probe_child(ctx, pos, child.move, child);
        if (child.pdp.isCheckmateSuccess()) {
            set_checkmate_child_in_defense(exact_record, child, i);
        }
        // 応手後の1手詰めは、詰ます手が手数の上限内の場合だけ調べる
        if (child.pdp == ProofDisproof::Unknown()
            && static_cast<int64_t>(pos.gamePly()) + 1 < ctx.max_game_ply) {
            if (try_fixed_escape(pos, ctx, child, escape_ci)) {
                ++child.node_count;
                set_checkmate_child_in_defense(exact_record, child, i);
            }
            else {
                ++frontier_count;
                sum_frontier_disproof += child.pdp.disproof;
            }
        }
        if (!child.pdp.isFinal()) {
            child.path_record = path_table.probe(child.board_index, child.board_secondary, child.stands[Black]);
            if (child_is_loop(child, current_path)) {
                set_loop_detection_record(exact_record, path_record, current_path, out_exact);
                return exact_record.proof_disproof;
            }
            if (kEnableGrandParentSimulation && child.pdp == ProofDisproof::Unknown()) {
                if (!simulation_suitable) {
                    simulation_suitable = grand_parent_simulation_suitable(ctx.move_history);
                }
                if (*simulation_suitable) {
                    grand_parent_simulation(pos, ctx, child);
                    if (child.pdp.isCheckmateSuccess()) {
                        set_checkmate_child_in_defense(exact_record, child, i);
                    }
                }
            }
        }
        if (child.pdp.isCheckmateFail()) {
            exact_record.proof_disproof = child.pdp;
            exact_record.best_move = child.move;
            exact_record.setDisproofPieces(required_pieces_before_move(
                child.proof_pieces,
                child.move, exact_record.stands[oppositeColor(ctx.attack_color)]));
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            return exact_record.proof_disproof;
        }
        find_child_dag_source(ctx, child, ctx.attack_color);
    }
    if (kEnableBlockingSimulation && exact_record.need_full_width == 1) {
        ++exact_record.need_full_width;
        for (size_t i = 0; i < children.size(); ++i) {
            if ((exact_record.solved & child_bit(i)) && children[i].move.isDrop()) {
                blocking_simulation(pos, ctx, threshold.proof, exact_record, children, i);
            }
        }
    }
    exact_record.last_move = current_parent_move;
    // OSL defines DISPROOF_AVERAGE in dfpn.cc, so the widening adjustment uses
    // the average disproof of frontier children.
    const uint32_t disproof_average = frontier_count ? sum_frontier_disproof / frontier_count : 1;
    std::array<char, kMoveBufferSize> target;
    for (bool first_iteration = true;; first_iteration = false) {
        std::fill(target.begin(), target.begin() + static_cast<std::ptrdiff_t>(children.size()), 0);
        uint32_t min_disproof = exact_record.min_pdp;
        uint32_t second_disproof = exact_record.min_pdp;
        uint64_t sum_proof = 0;
        uint64_t max_proof = 0;
        uint64_t max_drop_proof = 0;
        uint64_t max_proof_dag = 0;
        int max_children_depth = 0;
        bool false_branch_candidate = !exact_record.false_branch;
        size_t next_index = moves.size();

        for (size_t i = 0; i < children.size(); ++i) {
            if (exact_record.solved & child_bit(i)) {
                continue;
            }
            if (i > 0
                && min_disproof < ProofDisproof::DISPROOF_LIMIT
                && moves[i].fromAndTo() == moves[i - 1].fromAndTo()
                && !moves[i].isDrop()) {
                continue;
            }
            const ProofDisproof child = children[i].pdp;
            const uint32_t child_proof = child.proof;
            const uint32_t child_disproof = child.disproof;
            if (child.isCheckmateFail()) {
                exact_record.proof_disproof = child;
                exact_record.best_move = moves[i];
                exact_record.setDisproofPieces(required_pieces_before_move(
                    children[i].proof_pieces,
                    complete_move_for_position(pos, moves[i]), exact_record.stands[oppositeColor(ctx.attack_color)]));
                commit_record(pos, current_board_index, current_secondary, exact_record);
                store_out_exact(out_exact, exact_record);
                return child;
            }
            if (child_is_loop(children[i], current_path)) {
                set_loop_detection_record(exact_record, path_record, current_path, out_exact);
                return exact_record.proof_disproof;
            }
            if (children[i].path_record && !child.isFinal()) {
                max_children_depth = std::max(max_children_depth, children[i].path_record->distance);
            }
            else if (!children[i].path_record && path_record) {
                max_children_depth = path_record->distance + 1;
            }

            uint64_t proof = child_proof;
            if (children[i].path_record && !child.isFinal()) {
                if (children[i].path_record->distance <= path_record->distance
                    && (exact_record.need_full_width == 0 || min_disproof < ProofDisproof::DISPROOF_LIMIT)
                    && child_proof >= threshold.proof
                    && threshold.proof > kIgnoreUpwardProofThreshold) {
                    false_branch_candidate = false;
                    continue;
                }
                else if (kEnableNagaiDagTest && (exact_record.dag_moves & child_bit(i)) != 0) {
                    max_proof_dag = std::max(max_proof_dag, proof);
                    proof = 0;
                }
                else if (is_unattacked_drop_escape(pos, ctx.attack_color, moves[i])) {
                    max_drop_proof = std::max(max_drop_proof, proof);
                    proof = 0;
                }
            }
            target[i] = 1;
            if (false_branch_candidate && !child.isFinal()
                && (children[i].node_count == 0 || !is_osl_normal_move(children[i].best_reply)
                    || moves[i].isCapture() || osl_move_ptype(pos, moves[i]) != King)) {
                false_branch_candidate = false;
            }

            if (child_disproof < min_disproof
                || (child_disproof == min_disproof
                    && proof != 0
                    && (next_index == moves.size() || proof < children[next_index].pdp.proof))) {
                second_disproof = min_disproof;
                min_disproof = child_disproof;
                next_index = i;
            }
            else if (child_disproof < second_disproof) {
                second_disproof = child_disproof;
            }
            max_proof = std::max(max_proof, proof);
            sum_proof += proof;
        }

        if (false_branch_candidate) {
            exact_record.false_branch = true;
            Optional<OslmatePositionKey> goal;
            for (size_t i = 0; i < children.size(); ++i) {
                if (!target[i]) {
                    continue;
                }

                const ChildState& child = children[i];
                const auto goal_keys = board_keys_after_move(
                    child.board_index, child.board_secondary, ctx.attack_color, child.best_reply);
                const OslmatePositionKey child_goal{
                    goal_keys,
                    stand_pair_after_move(child.stands, ctx.attack_color, child.best_reply)[Black]
                };

                if (!goal) {
                    goal = child_goal;
                }
                else if (*goal != child_goal) {
                    exact_record.false_branch = false;
                    break;
                }
            }
        }
        if (exact_record.false_branch) {
            sum_proof = max_proof;
        }
        sum_proof += max_drop_proof + max_proof_dag;

        if (path_record && path_record->distance >= max_children_depth) {
            path_record->distance = max_children_depth - 1;
        }

        if (min_disproof >= ProofDisproof::DISPROOF_MAX) {
            exact_record.need_full_width = 1;
            exact_record.proof_disproof = ProofDisproof::Unknown();
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            return exact_record.proof_disproof;
        }

        if (kEnableKishimotoWidenThreshold
            && first_iteration
            && sum_proof >= threshold.proof
            && sum_proof > kIgnoreUpwardProofThreshold) {
            threshold.proof = static_cast<uint32_t>(sum_proof + 1);
            ctx.active_nodes.back().proof_limit = threshold.proof;
        }
        sum_proof = adjust_proof_sum(sum_proof, min_disproof, kRootProofTolerance);

        assert(min_disproof != 0);
        const ProofDisproof result{ static_cast<uint32_t>(sum_proof), min_disproof };
        const bool node_limit_reached = ctx.node_count + sum_proof >= ctx.node_limit;
        if (next_index == moves.size()
            || sum_proof >= threshold.proof
            || min_disproof >= threshold.disproof
            || node_limit_reached)
        {
            exact_record.proof_disproof = result;
            if (result.isCheckmateSuccess()) {
                if (kEnableBlockingVerify && exact_record.need_full_width == 0) {
                    exact_record.need_full_width = 1;
                    exact_record.proof_disproof = ProofDisproof::Unknown();
                    commit_record(pos, current_board_index, current_secondary, exact_record);
                    store_out_exact(out_exact, exact_record);
                    return exact_record.proof_disproof;
                }
                set_checkmate_in_defense(pos, ctx.attack_color, exact_record);
            }
            else if (next_index < children.size()) {
                store_dag_child(ctx, children[next_index], ctx.attack_color);
            }
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            set_path_node_count(path_record, exact_record.node_count);
            return exact_record.proof_disproof;
        }

        exact_record.best_move = moves[next_index];

        const Threshold child_threshold{
            oslmate_child_sum_threshold(
                threshold.proof,
                sum_proof,
                children[next_index].pdp.proof),
            static_cast<uint32_t>(std::min<uint64_t>(
                threshold.disproof,
                static_cast<uint64_t>(second_disproof) + disproof_average)),
        };
        {
            ChildMoveScope child_move(pos, ctx, children[next_index]);
            DfpnRecord child_exact(children[next_index].stands);
            attack(pos, ctx, child_threshold, &child_exact);
            // OSL uses next.record from the recursive node directly, not the threshold return value.
            copy_record_to_child(children[next_index], child_exact);
            children[next_index].path_record = ctx.returned_path_record;
        }
        if (children[next_index].pdp.isCheckmateFail()) {
            exact_record.proof_disproof = children[next_index].pdp;
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            exact_record.setDisproofPieces(required_pieces_before_move(
                children[next_index].proof_pieces,
                complete_move_for_position(pos, moves[next_index]), exact_record.stands[oppositeColor(ctx.attack_color)]));
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            set_path_node_count(path_record, exact_record.node_count);
            return exact_record.proof_disproof;
        }
        if (children[next_index].pdp.isCheckmateSuccess()) {
            set_checkmate_child_in_defense(exact_record, children[next_index], next_index);
        }
        if (ctx.node_count >= ctx.node_limit) {
            exact_record.proof_disproof = result;
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            commit_record(pos, current_board_index, current_secondary, exact_record);
            store_out_exact(out_exact, exact_record);
            set_path_node_count(path_record, exact_record.node_count);
            return result;
        }
        if (kEnableBlockingSimulation && children[next_index].move.isDrop()
            && children[next_index].pdp.isCheckmateSuccess()) {
            blocking_simulation(pos, ctx, threshold.proof, exact_record, children, next_index);
        }
    }
}

void OslDfPn::Impl::proof_oracle_attack(Position& pos, const OracleState& oracle, SearchContext& ctx,
    int proof_limit, DfpnRecord& out_record) {
    check_stop();
    if (pos.gamePly() >= ctx.max_game_ply || osl_tree_depth_limit_reached(ctx)) {
        throw DepthLimitReached();
    }

    // オラクル探索は呼び出し元が子局面の履歴を積んだ後に開始する。
    assert(!ctx.board_index_history.empty() && !ctx.board_secondary_history.empty() && !ctx.stand_history.empty());
    assert(!ctx.path_encodings.empty() && !ctx.path_records.empty());
    const PathEncoding current_path = ctx.path_encodings.back();
    const int my_distance = ctx.path_records.back()->distance + 1;
    DfpnPathTable::LoopToDominance loop = DfpnPathTable::LoopToDominance::NoLoop;
    PathRecord* path_record = path_state(ctx, pos, my_distance, loop);
    ReturnPathRecordScope return_path_record_scope{ ctx, path_record };
    VisitLock visit_lock(path_record);
    if (loop == DfpnPathTable::LoopToDominance::BadAttackLoop) {
        mark_initial_loop(path_record, current_path, &out_record);
        return;
    }
    PathRecordScope path_record_scope(ctx, path_record);

    const uint64_t node_count_org = ctx.node_count;
    ++ctx.node_count;

    const Key oracle_current_board_index = ctx.board_index_history.back();
    const uint64_t oracle_current_secondary = ctx.board_secondary_history.back();
    const auto current_stands = stand_pair(pos);
    DfpnRecord record = table.probe({ oracle_current_board_index, oracle_current_secondary }, current_stands,
        ctx.attack_color, draw_ply - pos.gamePly());
    if (record.proof_disproof.isFinal()) {
        out_record = record;
        return;
    }

    if (kEnableProofOracleAttackFixedDepthShortcut && record.node_count == 0
        && try_fixed_attack(pos, ctx, record)) {
        record.stands = current_stands;
        out_record = record;
        return;
    }

    assert(!ctx.move_history.empty());
    const Move current_parent_move = ctx.move_history.back();
    const DfpnRecord oracle_record = find_proof_oracle(oracle, ctx.attack_color, current_parent_move);
    if (!oracle_record.proof_disproof.isCheckmateSuccess() || !is_osl_normal_move(oracle_record.best_move)) {
        out_record = record;
        return;
    }

    const Move check_move = adjust_oracle_attack_move(pos, oracle_record.best_move,
        ctx.piece_numbers ? &*ctx.piece_numbers : nullptr);
    const Color mover = pos.turn();
    if (!is_osl_normal_move(check_move) || !oracle_traceable(oracle, mover, check_move)) {
        out_record = record;
        return;
    }

    std::vector<Move>& oracle_moves = ctx.moves_for_current_depth();
    oracle_moves.clear();
    oracle_moves.push_back(check_move);
    ActiveNodeScope oracle_active_node(ctx, record, oracle_moves);

    const auto child_keys = board_keys_after_move(oracle_current_board_index, oracle_current_secondary, mover, check_move);
    const Key child_board_index = child_keys.board_key;
    const uint64_t child_board_secondary = child_keys.board_secondary;
    const auto child_stands = stand_pair_after_move(ctx.stand_history.back(), mover, check_move);

    DfpnRecord child_exact = table.probe(child_keys, child_stands, ctx.attack_color, draw_ply - pos.gamePly() - 1);
    if (!child_exact.proof_disproof.isFinal()) {
        const PathRecord* child_path = path_table.probe(child_board_index, child_board_secondary, child_stands[Black]);
        if (child_is_loop(check_move, child_exact.proof_disproof, child_path, current_path)) {
            out_record = record;
            return;
        }
        const OracleState child_oracle = oracle_state_after_move(oracle, mover, check_move);
        ChildMoveScope child_move(pos, ctx, check_move, child_board_index, child_board_secondary, child_stands, true);
        proof_oracle_defense(pos, child_oracle, ctx, proof_limit, child_exact);
        if (is_pawn_drop_no_escape(check_move, child_exact.proof_disproof)) {
            child_exact.proof_disproof = ProofDisproof::PawnCheckmate();
        }
    }
    if (!child_exact.proof_disproof.isCheckmateSuccess()) {
        if (is_osl_normal_move(record.last_move)
            && record.last_move != current_parent_move
            && std::max(record.proof(), record.disproof()) >= kOracleDagFindThreshold) {
            find_dag_source(pos, ctx, record);
        }
        record.last_move = current_parent_move;
        out_record = record;
        return;
    }

    record.stands = current_stands;
    record.proof_disproof = child_exact.proof_disproof;
    record.proof_plies = child_exact.proof_plies + 1;
    record.best_move = check_move;
    record.last_move = current_parent_move;
    accumulate_record_node_count(record, node_count_org, ctx.node_count);
    record.proof_pieces_set = ProofPiecesType::Unset;
    record.setProofPieces(required_pieces_before_move(
        child_exact.proof_pieces,
        check_move, record.stands[ctx.attack_color]));
    commit_record(pos, oracle_current_board_index, oracle_current_secondary, record);
    out_record = record;
}

void OslDfPn::Impl::proof_oracle_defense(Position& pos, const OracleState& oracle, SearchContext& ctx,
    int proof_limit, DfpnRecord& out_record) {
    check_stop();
    if (pos.gamePly() >= ctx.max_game_ply || osl_tree_depth_limit_reached(ctx)) {
        throw DepthLimitReached();
    }

    // オラクル探索は呼び出し元が子局面の履歴を積んだ後に開始する。
    assert(!ctx.board_index_history.empty() && !ctx.board_secondary_history.empty() && !ctx.stand_history.empty());
    assert(!ctx.path_encodings.empty() && !ctx.path_records.empty());
    const PathEncoding current_path = ctx.path_encodings.back();
    const int my_distance = ctx.path_records.back()->distance + 1;
    DfpnPathTable::LoopToDominance loop = DfpnPathTable::LoopToDominance::NoLoop;
    PathRecord* path_record = path_state(ctx, pos, my_distance, loop);
    ReturnPathRecordScope return_path_record_scope{ ctx, path_record };
    VisitLock visit_lock(path_record);
    if (loop == DfpnPathTable::LoopToDominance::BadAttackLoop) {
        mark_initial_loop(path_record, current_path, &out_record);
        return;
    }
    PathRecordScope path_record_scope(ctx, path_record);

    const uint64_t node_count_org = ctx.node_count;
    ++ctx.node_count;
    const Square attacker_king = pos.kingSquare(ctx.attack_color);
    if (!pos.inCheck()
        || (isInSquare(attacker_king) && effect_has_at(pos, pos.turn(), attacker_king))) {
        DfpnRecord no_check_record;
        no_check_record.proof_disproof = ProofDisproof::NoCheckmate();
        out_record = no_check_record;
        return;
    }

    const Key oracle_current_board_index = ctx.board_index_history.back();
    const uint64_t oracle_current_secondary = ctx.board_secondary_history.back();
    const auto current_stands = stand_pair(pos);
    DfpnRecord exact_record = table.probe(
        { oracle_current_board_index, oracle_current_secondary }, current_stands, ctx.attack_color,
        draw_ply - pos.gamePly());
    if (exact_record.proof_disproof.isFinal()) {
        out_record = exact_record;
        return;
    }

    if (proof_limit > static_cast<int>(kProofSimulationTolerance)) {
        proof_limit = static_cast<int>(kProofSimulationTolerance);
    }

    exact_record.stands = current_stands;
    assert(!ctx.move_history.empty());
    const Move current_parent_move = ctx.move_history.back();
    const Move recorded_last_move = exact_record.last_move;
    exact_record.proof_pieces_set = ProofPiecesType::Unset;

    const Square delayed_to = update_delayed_to(pos, ctx.move_history, exact_record);
    std::vector<Move>& moves = ctx.moves_for_current_depth();
    generate_escape_moves(pos, moves, true, delayed_to,
        ctx.piece_numbers ? &*ctx.piece_numbers : nullptr);
    if (moves.empty()) {
        exact_record.proof_disproof = ProofDisproof::NoEscape();
        exact_record.setProofPieces(proof_pieces_leaf(pos, ctx.attack_color, exact_record.stands[ctx.attack_color]));
        out_record = exact_record;
        return;
    }

    ActiveNodeScope active_node(ctx, exact_record, moves);
    auto& children = active_node.prepare_children();
    const CheckInfo* escape_ci = nullptr;
    for (size_t i = 0; i < moves.size(); ++i) {
        ChildState& child = children[i];
        child.reset_for_move(moves[i]);
        if (exact_record.solved & child_bit(i)) {
            continue;
        }
        const Move complete_move = complete_move_for_position(pos, child.move);
        probe_child(ctx, pos, complete_move, child);
        if (child.pdp.isCheckmateSuccess()
            || (exact_record.node_count == 0 && child.node_count == 0
                && static_cast<int64_t>(pos.gamePly()) + 1 < ctx.max_game_ply
                && try_fixed_escape(pos, ctx, child, escape_ci))) {
            set_checkmate_child_in_defense(exact_record, child, i);
            continue;
        }

        if (child.pdp.isCheckmateFail()) {
            exact_record.proof_disproof = child.pdp;
            exact_record.best_move = child.move;
            exact_record.setDisproofPieces(required_pieces_before_move(
                child.proof_pieces,
                complete_move, exact_record.stands[oppositeColor(ctx.attack_color)]));
            commit_record(pos, oracle_current_board_index, oracle_current_secondary, exact_record);
            out_record = exact_record;
            return;
        }
        child.path_record = path_table.probe(child.board_index, child.board_secondary, child.stands[Black]);
    }

    for (size_t i = 0; i < moves.size(); ++i) {
        if (exact_record.solved & child_bit(i)) {
            continue;
        }
        if (child_is_loop(children[i], current_path)) {
            set_loop_detection_record(exact_record, path_record, current_path, &out_record);
            return;
        }
    }

    uint32_t sum_proof = 0;
    for (size_t next_i = 0; next_i < moves.size(); ++next_i) {
        const Move move = children[next_i].move;
        if (exact_record.solved & child_bit(next_i)) {
            continue;
        }
        assert(!children[next_i].pdp.isCheckmateSuccess());
        const Color mover = pos.turn();
        if (!oracle_traceable(oracle, mover, move)) {
            sum_proof = saturate_sum(static_cast<uint64_t>(sum_proof) + 1, ProofDisproof::PROOF_MAX);
            continue;
        }
        const Square next_to = move.to();
        if (sum_proof) {
            const Bitboard attack_effect = effect_set_at(pos, ctx.attack_color, next_to);
            if (attack_effect.isAny()) {
                const Bitboard defense_effect = effect_set_at(pos, pos.turn(), next_to);
                if (!defense_effect.isAny() || (defense_effect.popCount() == 1 && !move.isDrop())) {
                    continue;
                }
            }
        }
        const OracleState child_oracle = oracle_state_after_move(oracle, mover, move);
        DfpnRecord child_exact;
        {
            ChildMoveScope child_move(pos, ctx, children[next_i]);
            proof_oracle_attack(pos, child_oracle, ctx,
                proof_limit - static_cast<int>(sum_proof), child_exact);
        }

        const ProofDisproof child_record_pdp = child_exact.proof_disproof;
        if (child_record_pdp.isLoopDetection()) {
            set_loop_detection_record(exact_record, path_record, current_path, &out_record);
            return;
        }

        if (child_record_pdp.isCheckmateFail()) {
            exact_record.proof_disproof = child_record_pdp;
            exact_record.best_move = move;
            accumulate_record_node_count(exact_record, node_count_org, ctx.node_count);
            exact_record.setDisproofPieces(required_pieces_before_move(
                child_exact.proof_pieces,
                complete_move_for_position(pos, move), exact_record.stands[oppositeColor(ctx.attack_color)]));
            commit_record(pos, oracle_current_board_index, oracle_current_secondary, exact_record);
            out_record = exact_record;
            return;
        }

        if (child_record_pdp.isCheckmateSuccess()) {
            copy_record_to_child(children[next_i], child_exact);
            set_checkmate_child_in_defense(exact_record, children[next_i], next_i);
        }
        sum_proof = saturate_sum(static_cast<uint64_t>(sum_proof) + child_record_pdp.proof, ProofDisproof::PROOF_MAX);
        if (static_cast<int>(sum_proof) > proof_limit) {
            break;
        }
    }

    if (sum_proof == 0) {
        set_checkmate_in_defense(pos, ctx.attack_color, exact_record);
        out_record = exact_record;
        return;
    }
    if (is_osl_normal_move(recorded_last_move)
        && recorded_last_move != current_parent_move
        && std::max(exact_record.proof(), exact_record.disproof()) >= kOracleDagFindThreshold) {
        find_dag_source(pos, ctx, exact_record);
    }
    exact_record.last_move = current_parent_move;
    out_record = exact_record;
}

void OslDfPn::Impl::simulate_oracle_child(Position& pos, SearchContext& ctx, const OracleState& oracle,
    const int proof_limit, ChildState& child) {
    ChildMoveScope child_move(pos, ctx, child);
    DfpnRecord child_exact;
    proof_oracle_attack(pos, oracle, ctx, proof_limit, child_exact);
    copy_record_to_child(child, child_exact);
    child.path_record = ctx.returned_path_record;
}

void OslDfPn::Impl::blocking_simulation(Position& pos, SearchContext& ctx, const int proof_limit, DfpnRecord& exact_record,
    std::vector<ChildState>& children, const size_t oracle_index) {
    assert(oracle_index < children.size());
    assert(exact_record.solved & child_bit(oracle_index));

    const PathEncoding current_path = ctx.path_encodings.back();
    const Move oracle_move = children[oracle_index].move;
    const Square target = oracle_move.to();
    const Color mover = pos.turn();
    const auto current_stands = ctx.stand_history.back();
    const OracleState current_oracle = oracle_state_from_current_node(
        ctx.board_index_history.back(), ctx.board_secondary_history.back(), current_stands);
    const OracleState oracle = oracle_state_after_move(current_oracle, mover, oracle_move);
    for (size_t i = 0; i < children.size(); ++i) {
        if (exact_record.solved & child_bit(i)) {
            continue;
        }
        if (child_is_loop(children[i], current_path)) {
            break;
        }
        if (children[i].pdp.isFinal() || children[i].move.to() != target) {
            continue;
        }
        if (!oracle_traceable(oracle, mover, children[i].move)) {
            continue;
        }
        simulate_oracle_child(pos, ctx, oracle, proof_limit, children[i]);
        if (children[i].pdp.isCheckmateSuccess()) {
            set_checkmate_child_in_defense(exact_record, children[i], i);
        }
    }
}

void OslDfPn::Impl::grand_parent_simulation(Position& pos, SearchContext& ctx, ChildState& child) {
    assert(child.pdp == ProofDisproof::Unknown());

    if (ctx.active_nodes.size() < 3) {
        return;
    }
    const SearchContext::ActiveNode& grandparent_node = ctx.active_nodes[ctx.active_nodes.size() - 3];
    if (!grandparent_node.children) {
        return;
    }
    const auto& grandparent_moves = grandparent_node.moves;
    const std::vector<ChildState>& grandparent_children = *grandparent_node.children;
    const uint32_t grandparent_proof_limit = grandparent_node.proof_limit;
    const DfpnRecord& grandparent_record = grandparent_node.record;

    const auto grandparent_it = std::find(grandparent_moves.begin(), grandparent_moves.end(), child.move);
    if (grandparent_it == grandparent_moves.end()) {
        return;
    }

    const size_t grandparent_index = static_cast<size_t>(grandparent_it - grandparent_moves.begin());
    assert(grandparent_moves.size() == grandparent_children.size());
    const bool grandparent_solved =
        (grandparent_record.solved & child_bit(grandparent_index)) != 0;
    const bool grandparent_success = grandparent_solved
        || grandparent_children[grandparent_index].pdp.isCheckmateSuccess();
    if (!grandparent_success) {
        return;
    }

    const Color mover = pos.turn();
    const OracleState grandparent_oracle = oracle_state_from_current_node(
        grandparent_node.board_index, grandparent_node.board_secondary, grandparent_node.stands);
    const OracleState oracle = oracle_state_after_move(grandparent_oracle, mover, child.move);

    simulate_oracle_child(pos, ctx, oracle, grandparent_proof_limit, child);
}

int OslDfPn::Impl::pv_attack(Position& pos, PvDepthTable& pv_table, Move& best_move, const int remaining,
    const Key board_index, const uint64_t board_secondary, OslPieceNumberState* piece_numbers) {
    best_move = Move::moveNone();
    const Color mover = pos.turn();
    // 探索と同様に、手数の上限に達した局面からは指さない
    if (remaining <= 0) {
        return pv_table.proven && pos.gamePly() < draw_ply ? -1 : kPvDepthLimit;
    }
    if (const Move mate1 = immediate_mate_move_in_1_osl(pos, piece_numbers)) {
        pv_table.store(board_index, board_secondary, pos.hand(Black), 1, mate1);
        best_move = mate1;
        return 1;
    }
    if (kEnableFixedDepthShortcut) {
        // 証明済みなら探索深さの端でも3手詰めを確認できる。引き分け手数は超えない。
        const bool mate_in_1_only = remaining < 3
            && (!pv_table.proven || static_cast<int64_t>(pos.gamePly()) + 2 >= draw_ply);
        if (const int depth = fixed_attack_after_immediate_test(pos, mover, best_move, nullptr, piece_numbers, mate_in_1_only)) {
            pv_table.store(board_index, board_secondary, pos.hand(Black), depth, best_move);
            return depth;
        }
        if (mate_in_1_only) {
            // 上限を短くする前に記録した3手以上の詰みは使えない。
            return kPvDepthLimit;
        }
    }

    const DfpnRecord record = probe_for_output(pos, { board_index, board_secondary }, mover);
    if (!record.proof_disproof.isCheckmateSuccess()) {
        return !pv_table.proven && !record.proof_disproof.isFinal() ? kPvUnresolved : -1;
    }

    int recorded = 0;
    if (pv_table.find(board_index, board_secondary, pos.hand(Black),
        pv_table.proven ? draw_ply - pos.gamePly() : remaining, recorded, best_move)) {
        return recorded;
    }

    if (!record.best_move) {
        pv_table.store(board_index, board_secondary, pos.hand(Black), 0, Move::moveNone());
        return 0;
    }

    pv_table.store(board_index, board_secondary, pos.hand(Black), -1, Move::moveNone());
    const auto keys = board_keys_after_move(board_index, board_secondary, mover, record.best_move);
    StateInfo st;
    pos.doMove(record.best_move, st);
    const auto child_stands = stand_pair(pos);
    assert(keys == make_oslmate_board_key(pos));
    DfpnRecord child_record = table.probe(keys, child_stands, mover, draw_ply - pos.gamePly());
    if (!child_record.proof_disproof.isCheckmateSuccess()) {
        const auto oracle = oracle_state_from_current_node(keys.board_key, keys.board_secondary, child_stands);
        child_record = find_proof_oracle(oracle, mover, record.best_move);
    }
    int depth = -1;
    if (child_record.proof_disproof.isCheckmateSuccess() && child_record.proof_plies <= draw_ply - pos.gamePly()) {
        OslPieceNumberState::Undo piece_undo;
        const bool piece_ok = piece_numbers && piece_numbers->apply_move(record.best_move, &piece_undo);
        Move child_best;
        depth = pv_defense(pos, pv_table, child_best, remaining - 1,
            keys.board_key, keys.board_secondary, piece_ok ? piece_numbers : nullptr);
        if (piece_ok) {
            piece_numbers->undo_move(piece_undo);
        }
    }
    pos.undoMove(record.best_move);
    if (depth < 0) {
        return depth == kPvDepthLimit ? kPvDepthLimit : 0;
    }
    best_move = record.best_move;
    pv_table.store(board_index, board_secondary, pos.hand(Black), depth + 1, best_move);
    return depth + 1;
}

int OslDfPn::Impl::pv_defense(Position& pos, PvDepthTable& pv_table, Move& best_move, const int remaining,
    const Key board_index, const uint64_t board_secondary, OslPieceNumberState* piece_numbers) {
    best_move = Move::moveNone();
    if (!pos.inCheck() || table.probe({ board_index, board_secondary }, stand_pair(pos),
        oppositeColor(pos.turn())).proof_disproof.isCheckmateFail()) {
        return -1;
    }
    // 手数の上限でも、王手に対する合法手がなければ詰みの終端として扱う。
    if (remaining <= 0) {
        if (pv_table.proven && pos.gamePly() < draw_ply) {
            return -1;
        }
        return MoveList<LegalAll>(pos).size() == 0 ? 0 : kPvDepthLimit;
    }
    int recorded = 0;
    if (pv_table.find(board_index, board_secondary, pos.hand(Black),
        pv_table.proven ? draw_ply - pos.gamePly() : remaining, recorded, best_move)) {
        return recorded;
    }
    pv_table.store(board_index, board_secondary, pos.hand(Black), -1, Move::moveNone());
    const size_t depth_index = static_cast<size_t>(pos.gamePly() - pv_table.root_ply) / 2;
    if (pv_moves.size() <= depth_index) {
        pv_moves.resize(depth_index + 1);
    }
    auto& moves = pv_moves[depth_index];
    generate_escape_moves(pos, moves, true, SquareNum, piece_numbers);
    if (moves.empty()) {
        pv_table.store(board_index, board_secondary, pos.hand(Black), 0, Move::moveNone());
        return 0;
    }

    const CheckInfo ci(pos);
    int result = 0;
    for (size_t i = 0; i < moves.size(); ++i) {
        const Move move = moves[i];
        const Color mover = pos.turn();
        const auto keys = board_keys_after_move(board_index, board_secondary, mover, move);
        StateInfo st;
        pos.doMove(move, st, ci, pos.moveGivesCheck(move, ci));
        assert(keys == make_oslmate_board_key(pos));
        const bool expect_more = i == 0 || pv_table.expect_more_depth(
            oppositeColor(mover), keys.board_key, keys.board_secondary, pos.hand(Black), result);
        int depth = 0;
        if (expect_more) {
            OslPieceNumberState::Undo piece_undo;
            const bool piece_ok = piece_numbers && piece_numbers->apply_move(move, &piece_undo);
            Move child_best;
            depth = pv_attack(pos, pv_table, child_best, remaining - 1,
                keys.board_key, keys.board_secondary, piece_ok ? piece_numbers : nullptr);
            if (piece_ok) {
                piece_numbers->undo_move(piece_undo);
            }
        }
        pos.undoMove(move);
        if (!expect_more) {
            continue;
        }
        if (depth == kPvUnresolved) {
            // OSLでは未確定の攻めを5手相当として応手を比較する。
            // 比較にだけ使い、手順がない枝は読み筋として返さない。
            constexpr int unresolved_depth = 1 + 5;
            if (result < unresolved_depth) {
                result = unresolved_depth;
                best_move = Move::moveNone();
            }
            continue;
        }
        if (depth < 0) {
            best_move = Move::moveNone();
            return depth;
        }
        if (result < depth + 1) {
            result = depth + 1;
            best_move = move;
        }
    }
    if (!best_move) {
        return -1;
    }
    pv_table.store(board_index, board_secondary, pos.hand(Black), result, best_move);
    return result;
}

void OslDfPn::Impl::retrieve_pv(Position& pos, OslmateBoardKey keys, const bool attack_node, const bool proven,
    std::vector<u32>& pv) {
    pv.clear();
    const int limit = remaining_plies(pos);
    if (limit == 0) {
        return;
    }
    PvDepthTable pv_table(proven, pos.gamePly());
    pv_states.clear();
    pv_states.reserve(static_cast<size_t>(limit));

    Optional<OslPieceNumberState> piece_numbers = OslPieceNumberState::from_position(pos);
    for (int i = 0; i < limit; ++i) {
        Move next;
        const bool attack_turn = attack_node ^ ((i % 2) != 0);
        // 証明済みの手順は各局面から復元し、出力だけを現在の深さで切る。
        const int remaining = pv_table.proven ? remaining_plies(pos) : limit - i;
        if (attack_turn) {
            pv_attack(pos, pv_table, next, remaining, keys.board_key, keys.board_secondary,
                piece_numbers ? &*piece_numbers : nullptr);
        }
        else {
            pv_defense(pos, pv_table, next, remaining, keys.board_key, keys.board_secondary,
                piece_numbers ? &*piece_numbers : nullptr);
        }
        if (!next) {
            break;
        }
        pv.push_back(next.value());
        keys = board_keys_after_move(keys.board_key, keys.board_secondary, pos.turn(), next);
        if (piece_numbers && !piece_numbers->apply_move(next)) {
            piece_numbers.reset();
        }
        pv_states.emplace_back();
        pos.doMove(next, pv_states.back());
        assert(keys == make_oslmate_board_key(pos));
    }

    const bool incomplete = !pv_table.proven && !pv.empty()
        && (!pos.inCheck() || MoveList<LegalAll>(pos).size() != 0);
    for (auto it = pv.rbegin(); it != pv.rend(); ++it) {
        pos.undoMove(Move(*it));
    }
    if (incomplete) {
        pv.clear();
    }
}

OslDfPn::OslDfPn() : impl_(std::make_unique<Impl>()) {
    reset_search_state(impl_->hash_growth_limit);
}

OslDfPn::OslDfPn(const OslDfPn& dfpn) : impl_(std::make_unique<Impl>()) {
    reset_config_from(dfpn);
}

OslDfPn::OslDfPn(const int max_depth, const uint32_t max_search_node, const int draw_ply)
    : OslDfPn() {
    set_maxdepth(max_depth);
    set_max_search_node(max_search_node);
    set_draw_ply(draw_ply);
}

OslDfPn::~OslDfPn() = default;

OslDfPn& OslDfPn::operator=(const OslDfPn& r) {
    if (this != &r) {
        reset_config_from(r);
    }
    return *this;
}

void OslDfPn::reset_config_from(const OslDfPn& other) {
    set_maxdepth(other.impl_->max_depth);
    set_max_search_node(other.impl_->max_search_node);
    impl_->draw_ply = other.impl_->draw_ply;
    reset_search_state(other.impl_->hash_growth_limit);
}

static OslDfPn::Result to_dfpn_result(const ProofDisproof& pdp) {
    if (pdp.isCheckmateSuccess()) {
        return OslDfPn::Mate;
    }
    if (pdp.isCheckmateFail()) {
        return OslDfPn::NoMate;
    }
    return OslDfPn::Unknown;
}

void OslDfPn::reset_search_state(const size_t hash_growth_limit) {
    // clear() ではプールに領域が残るため、ハッシュ縮小時だけ表とプールを作り直す。
    if (hash_growth_limit < impl_->hash_growth_limit) {
        auto fresh = std::make_unique<Impl>();
        fresh->max_depth = impl_->max_depth;
        fresh->max_search_node = impl_->max_search_node;
        fresh->draw_ply = impl_->draw_ply;
        impl_ = std::move(fresh);
    }
    impl_->hash_growth_limit = hash_growth_limit;
    impl_->stop.store(false, std::memory_order_relaxed);
    impl_->has_search = false;
    impl_->root_proof.reset();
    impl_->root_attack_color = Black;
    impl_->table.reset_for_new_search(impl_->hash_growth_limit);
    impl_->path_table.reset_for_new_search(impl_->hash_growth_limit);
    searchedNode = 0;
    result_ = Unknown;
}

static bool has_defender_king(const Position& pos, const bool is_or_node) {
    // 片玉詰将棋では攻め方の玉を省略できる。
    const Color defender = is_or_node ? oppositeColor(pos.turn()) : pos.turn();
    return pos.kingSquare(defender) != SquareNum;
}

bool OslDfPn::begin_search(const Position& pos, const bool is_or_node) {
    reset_search_state(impl_->hash_growth_limit);
    impl_->root_attack_color = is_or_node ? pos.turn() : oppositeColor(pos.turn());
    impl_->has_search = true;
    return has_defender_king(pos, is_or_node) && impl_->max_search_node != 0;
}

bool OslDfPn::dfpn(Position& pos) {
    if (!begin_search(pos, true)) {
        return false;
    }

    ProofDisproof result = ProofDisproof::Unknown();

    uint32_t limit = std::min(kRootSearchInitialNodeLimit, impl_->max_search_node);

    Impl::SearchContext ctx(*impl_, pos, limit);
    while (true) {
        DfpnRecord root(pos);
        try {
            result = impl_->attack(pos, ctx, { kRootProofTolerance, kRootDisproofTolerance }, &root);
        }
        catch (const DepthLimitReached&) {
            result = ProofDisproof::Unknown();
        }
        catch (const Impl::SearchStopped&) {
            searchedNode += ctx.node_count;
            return false;
        }
        if (ctx.returned_path_record && ctx.returned_path_record->hasTwin(ctx.path_encodings.front())) {
            result = ProofDisproof::LoopDetection();
        }
        if (result.isCheckmateSuccess()) {
            impl_->root_proof = Impl::RootProof{
                { ctx.board_index_history.front(), ctx.board_secondary_history.front() }, root };
        }

        searchedNode += ctx.node_count;
        if (result.isFinal() || limit >= impl_->max_search_node) {
            break;
        }
        limit = next_root_search_limit(limit, impl_->max_search_node);
        ctx.restart(pos, limit);
        impl_->path_table.clear();
    }
    result_ = to_dfpn_result(result);
    return result.isCheckmateSuccess();
}

bool OslDfPn::dfpn_andnode(Position& pos) {
    if (!begin_search(pos, false)) {
        return false;
    }
    ProofDisproof result = ProofDisproof::Unknown();
    Impl::SearchContext ctx(*impl_, pos, impl_->max_search_node);
    const Threshold threshold{ kRootProofTolerance, kRootDisproofTolerance };
    try {
        // OSL の hasEscapeMove と同じく、全幅で読み直すときもノード数を引き継ぐ。
        // 応手なしの場合は置換表に保存されないため、ルートから直接結果を受け取る。
        DfpnRecord root(pos);
        result = impl_->defense(pos, ctx, threshold, &root);
        if (root.need_full_width) {
            result = impl_->defense(pos, ctx, threshold);
        }
        if (ctx.returned_path_record && ctx.returned_path_record->hasTwin(ctx.path_encodings.front())) {
            result = ProofDisproof::LoopDetection();
        }
    }
    catch (const DepthLimitReached&) {
        result = ProofDisproof::Unknown();
    }
    catch (const Impl::SearchStopped&) {
        searchedNode = ctx.node_count;
        return false;
    }
    searchedNode = ctx.node_count;
    result_ = to_dfpn_result(result);
    return result.isCheckmateSuccess();
}

void OslDfPn::dfpn_stop(const bool stop) {
    impl_->stop.store(stop, std::memory_order_relaxed);
}

Move OslDfPn::dfpn_move(Position& pos) {
    return impl_->probe_for_output(pos, make_oslmate_board_key(pos), impl_->root_attack_color).best_move;
}

ProofDisproof OslDfPn::dfpn_probe(Position& pos, Move* best_move) {
    const DfpnRecord record = impl_->table.probe(pos, impl_->root_attack_color);
    if (best_move) {
        *best_move = record.best_move;
    }
    return record.proof_disproof;
}

static ns_dfpn::ProbeRecord make_probe_record(const OslmateBoardKey& keys, const DfpnRecord& record) {
    ns_dfpn::ProbeRecord out;
    out.proof_disproof = record.proof_disproof;
    out.best_move = record.best_move;
    out.last_move = record.last_move;
    out.last_to = record.last_to;
    out.black_stand = record.stands[Black];
    out.white_stand = record.stands[White];
    out.proof_pieces = record.proof_pieces;
    out.board_key = keys.board_key;
    out.board_secondary = keys.board_secondary;
    out.proof_pieces_set = static_cast<int>(record.proof_pieces_set);
    out.node_count = record.node_count;
    out.min_pdp = record.min_pdp;
    out.solved = record.solved;
    out.dag_moves = record.dag_moves;
    out.need_full_width = record.need_full_width;
    out.false_branch = record.false_branch;
    out.dag_terminal = record.dag_terminal;
    return out;
}

ns_dfpn::ProbeRecord OslDfPn::dfpn_probe_record(Position& pos) {
    const auto keys = make_oslmate_board_key(pos);
    return make_probe_record(keys, impl_->table.probe(keys, stand_pair(pos), impl_->root_attack_color));
}

ns_dfpn::ProbeRecord OslDfPn::dfpn_probe_exact_record(Position& pos) {
    const auto keys = make_oslmate_board_key(pos);
    const DfpnRecord* exact = impl_->table.exact(keys, pos.hand(Black));
    return make_probe_record(keys, exact ? *exact : DfpnRecord(pos));
}

void OslDfPn::get_pv(Position& pos, std::vector<u32>& pv) {
    const bool attack_node = !impl_->has_search || pos.turn() == impl_->root_attack_color;
    get_pv(pos, attack_node, pv);
}

void OslDfPn::get_pv(Position& pos, const bool is_or_node, std::vector<u32>& pv) {
    if (!has_defender_king(pos, is_or_node)) {
        pv.clear();
        return;
    }
    const auto keys = make_oslmate_board_key(pos);
    impl_->retrieve_pv(pos, keys, is_or_node, impl_->has_pv_proof(pos, keys), pv);
}

int OslDfPn::pv_depth(Position& pos, const bool is_or_node) {
    if (!has_defender_king(pos, is_or_node)) {
        return -1;
    }
    const auto keys = make_oslmate_board_key(pos);
    const bool proven = impl_->has_pv_proof(pos, keys);
    if (!proven && !is_or_node) {
        // 未確定の応手では、詰みまで復元できた手順だけを数える。
        std::vector<u32> pv;
        impl_->retrieve_pv(pos, keys, false, false, pv);
        if (!pv.empty()) {
            return static_cast<int>(pv.size());
        }
        return pos.inCheck() && MoveList<LegalAll>(pos).size() == 0 ? 0 : -1;
    }
    OslDfPn::Impl::PvDepthTable table(proven, pos.gamePly());
    Move best;
    const int limit = impl_->remaining_plies(pos);
    Optional<OslPieceNumberState> piece_numbers = OslPieceNumberState::from_position(pos);
    const int depth = is_or_node
        ? impl_->pv_attack(pos, table, best, limit, keys.board_key, keys.board_secondary,
            piece_numbers ? &*piece_numbers : nullptr)
        : impl_->pv_defense(pos, table, best, limit, keys.board_key, keys.board_secondary,
            piece_numbers ? &*piece_numbers : nullptr);
    return depth < 0 || (is_or_node && !best) ? -1 : depth;
}

void OslDfPn::set_draw_ply(const int draw_ply) {
    // 着手後の手数はintで表現できる範囲に収める(INT_MAX手目からは指せない)
    impl_->draw_ply = std::min<int64_t>(static_cast<int64_t>(draw_ply) + 1, INT_MAX);
}

void OslDfPn::set_maxdepth(const int depth) {
    impl_->max_depth = std::max(0, depth);
}

void OslDfPn::set_max_search_node(const uint32_t max_search_node) {
    impl_->max_search_node = max_search_node;
}

void OslDfPn::set_hash(const uint64_t hashMB) {
    reset_search_state(Impl::growth_limit_from_hash(hashMB));
}

