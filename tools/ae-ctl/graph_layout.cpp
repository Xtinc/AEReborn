#include "graph_model.h"
#include <algorithm>
#include <deque>
#include <stdexcept>
#include <tuple>

namespace graph
{
namespace
{
constexpr double gap = 24;
constexpr double gutter = 80;

void stack_branches(Graph &g)
{
    for (auto &card : g.cards)
        for (auto &out : card.outputs)
        {
            // Sort individual branches, never the physical ports on a card.
            const auto key = [&](Index index) {
                const auto &e = g.edges[index];
                const auto &dst = g.cards[e.to];
                return std::make_tuple(dst.pos.y + dst.inputs[e.input].y, dst.id, e.input);
            };
            std::stable_sort(out.edges.begin(), out.edges.end(), [&](Index a, Index b) { return key(a) < key(b); });
            double cursor = out.y - (out.height + 1) / 2;
            for (const auto index : out.edges)
            {
                auto &edge = g.edges[index];
                edge.offset = cursor + (edge.width + 1) / 2;
                cursor += edge.width + 1;
            }
        }
}

// Long edges get a virtual vertex in each intermediate column. Its height reserves
// space for the entire ribbon, even if surrounding nodes have different sizes.
struct Link
{
    Index vertex;
    double anchor;
};

struct Vertex
{
    double height = 0, y = 0, order = 0;
    std::vector<Link> left, right;
};

struct Column
{
    double x = 0, width = 0;
    std::vector<Index> nodes;
};

std::vector<Index> ranks(const Graph &g, bool active_only)
{
    std::vector<Index> rank(g.cards.size()), degree(g.cards.size());
    for (const auto &e : g.edges)
        if (!active_only || (g.cards[e.from].active && g.cards[e.to].active))
            ++degree[e.to];
    std::deque<Index> ready;
    for (Index i = 0; i < g.cards.size(); ++i)
        if ((!active_only || g.cards[i].active) && degree[i] == 0)
            ready.push_back(i);
    while (!ready.empty())
    {
        const auto i = ready.front();
        ready.pop_front();
        for (const auto &p : g.cards[i].outputs)
            for (const auto edge : p.edges)
            {
                const auto j = g.edges[edge].to;
                if (active_only && !g.cards[j].active)
                    continue;
                rank[j] = std::max(rank[j], rank[i] + 1);
                if (--degree[j] == 0)
                    ready.push_back(j);
            }
    }
    if (std::any_of(degree.begin(), degree.end(), [](Index d) { return d != 0; }))
        throw std::runtime_error("Cannot lay out a cycle in the audio graph");
    return rank;
}

// Project desired top coordinates onto the non-overlap constraints. Subtracting
// cumulative heights reduces this to isotonic regression (pool adjacent violators).
void align(Column &column, std::vector<Vertex> &vertices, bool forward)
{
    struct Block
    {
        Index first, count;
        double sum;
        double mean() const { return sum / count; }
    };
    std::vector<Block> blocks;
    double offset = 0;
    for (Index i = 0; i < column.nodes.size(); ++i)
    {
        const auto &v = vertices[column.nodes[i]];
        const auto &links = forward ? v.left : v.right;
        double desired = 0;
        for (const auto &link : links)
            desired += vertices[link.vertex].y + link.anchor;
        desired = links.empty() ? v.y : desired / links.size();
        blocks.push_back({i, 1, desired - offset});
        while (blocks.size() > 1 && blocks[blocks.size() - 2].mean() > blocks.back().mean())
        {
            const auto tail = blocks.back();
            blocks.pop_back();
            blocks.back().sum += tail.sum;
            blocks.back().count += tail.count;
        }
        offset += v.height + gap;
    }
    offset = 0;
    for (const auto &block : blocks)
        for (Index i = block.first; i < block.first + block.count; ++i)
        {
            auto &v = vertices[column.nodes[i]];
            v.y = block.mean() + offset;
            offset += v.height + gap;
        }
}

void sweep(std::vector<Column> &columns, std::vector<Vertex> &vertices, bool forward, bool sort)
{
    for (Index step = 0; step < columns.size(); ++step)
    {
        auto &column = columns[forward ? step : columns.size() - 1 - step];
        if (sort)
        {
            for (const auto id : column.nodes)
            {
                auto &v = vertices[id];
                const auto &links = forward ? v.left : v.right;
                if (links.empty())
                    continue;
                double sum = 0;
                for (const auto &link : links)
                {
                    const auto &other = vertices[link.vertex];
                    sum += other.y + link.anchor + v.height / 2;
                }
                v.order = sum / links.size();
            }
            std::stable_sort(column.nodes.begin(), column.nodes.end(),
                             [&](Index a, Index b) { return vertices[a].order < vertices[b].order; });
        }
        align(column, vertices, forward);
    }
}

void automatic(Graph &g)
{
    const auto rank = ranks(g, true);
    std::vector<Column> columns;
    std::vector<Vertex> vertices(g.cards.size());
    std::vector<std::vector<Index>> lanes(g.edges.size());
    for (Index i = 0; i < g.cards.size(); ++i)
    {
        const auto &card = g.cards[i];
        if (!card.active)
            continue;
        if (rank[i] >= columns.size())
            columns.resize(rank[i] + 1);
        auto &col = columns[rank[i]];
        col.nodes.push_back(i);
        col.width = std::max(col.width, card.width);
        vertices[i].height = card.box_height();
    }
    for (Index i = 0; i < g.edges.size(); ++i)
    {
        const auto &e = g.edges[i];
        if (!g.cards[e.from].active || !g.cards[e.to].active)
            continue;
        for (Index j = rank[e.from] + 1; j < rank[e.to]; ++j)
        {
            columns[j].nodes.push_back(vertices.size());
            lanes[i].push_back(vertices.size());
            vertices.emplace_back();
            vertices.back().height = e.width;
        }
    }

    double x = 16;
    for (auto &column : columns)
    {
        column.x = x;
        x += column.width + gutter;
        double y = 0;
        for (const auto index : column.nodes)
        {
            auto &v = vertices[index];
            v.y = y;
            v.order = y + v.height / 2;
            y += v.height + gap;
        }
    }

    // The draft's full topology gives idle sinks a column near their producers,
    // without allowing draft-only links to move the active cards.
    std::vector<Index> idle;
    for (Index i = 0; i < g.cards.size(); ++i)
        if (!g.cards[i].active)
            idle.push_back(i);
    if (!idle.empty())
    {
        const auto draft = ranks(g, false);
        std::stable_sort(idle.begin(), idle.end(), [&](Index a, Index b) { return draft[a] < draft[b]; });
        double cursor = 16;
        for (auto i : idle)
        {
            const double preferred = draft[i] < columns.size() ? columns[draft[i]].x : x;
            auto &c = g.cards[i];
            c.pos.x = std::max(cursor, preferred);
            cursor = c.pos.x + c.width + 36;
        }
    }

    // First find a crossing-reducing order, then align once more using the
    // resulting order of the branches within each output port.
    double bottom = 0;
    for (int pass = 0; pass < 2; ++pass)
    {
        stack_branches(g);
        for (auto &v : vertices)
        {
            v.left.clear();
            v.right.clear();
        }
        for (Index i = 0; i < g.edges.size(); ++i)
        {
            const auto &e = g.edges[i];
            if (!g.cards[e.from].active || !g.cards[e.to].active)
                continue;
            Index prev = e.from;
            double anchor = e.offset;
            const auto connect = [&](Index next, double port) {
                vertices[prev].right.push_back({next, port - anchor});
                vertices[next].left.push_back({prev, anchor - port});
                prev = next;
                anchor = port;
            };
            for (auto lane : lanes[i])
                connect(lane, e.width / 2);
            connect(e.to, g.cards[e.to].inputs[e.input].y);
        }
        for (int round = 0; round < 4; ++round)
        {
            sweep(columns, vertices, true, pass == 0 && round < 3);
            sweep(columns, vertices, false, pass == 0 && round < 3);
        }
        double top = columns.empty() ? 0 : vertices[columns.front().nodes.front()].y;
        for (const auto &col : columns)
            for (auto i : col.nodes)
                top = std::min(top, vertices[i].y);
        bottom = 0;
        for (const auto &col : columns)
            for (auto i : col.nodes)
            {
                auto &v = vertices[i];
                v.y += 16 - top;
                bottom = std::max(bottom, v.y + v.height);
                if (i < g.cards.size())
                    g.cards[i].pos = {col.x, v.y};
            }
        for (auto i : idle)
            g.cards[i].pos.y = bottom ? bottom + 48 : 16;
    }

    for (Index i = 0; i < g.edges.size(); ++i)
    {
        auto &e = g.edges[i];
        const auto &src = g.cards[e.from], &dst = g.cards[e.to];
        if (src.active && dst.active)
        {
            const auto &col = columns[rank[e.from]];
            if (src.width < col.width)
                e.path.push_back({col.x + col.width, src.pos.y + e.offset});
            Index j = rank[e.from];
            for (auto lane : lanes[i])
            {
                const auto &mid = columns[++j];
                const auto y = vertices[lane].y + e.width / 2;
                e.path.push_back({mid.x, y});
                e.path.push_back({mid.x + mid.width, y});
            }
        }
        else
        {
            // A free horizontal channel above the detached row connects either
            // side of the active graph without crossing intervening cards.
            const auto right = src.active ? columns[rank[e.from]].width : src.width;
            const double a = src.pos.x + right + 12, b = dst.pos.x - 12;
            const double y = bottom ? bottom + 20 : 3;
            e.path = {{a, src.pos.y + e.offset}, {a, y}, {b, y}, {b, dst.pos.y + dst.inputs[e.input].y}};
            e.curved = false;
        }
    }
}
} // namespace

void arrange(Graph &g)
{
    automatic(g);
    for (const auto &c : g.cards)
    {
        g.width = std::max(g.width, c.pos.x + c.width);
        g.height = std::max(g.height, c.pos.y + c.box_height());
    }
    if (!g.cards.empty())
    {
        g.width += 16;
        g.height += 16;
    }
}
} // namespace graph
