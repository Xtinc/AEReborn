#include "graph_model.h"
#include <algorithm>
#include <set>

namespace graph
{
namespace
{
struct Box
{
    double left, top, right, bottom;
};

bool overlaps(const Box &a, const Box &b)
{
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

Point curve(Point a, Point b, double t)
{
    return {a.x + (b.x - a.x) * t * (1.5 - t * (1.5 - t)), a.y + (b.y - a.y) * t * t * (3 - 2 * t)};
}

// Each cubic is monotone in x and y. Consecutive samples bound the whole
// interval, so a narrow obstacle between sample points is still detected.
std::vector<Box> spans(Point a, Point b, double pad, bool curved)
{
    std::vector<Box> boxes;
    const int steps = curved ? 24 : 1;
    const double dx = curved ? 0 : pad;
    Point prev = a;
    for (int i = 1; i <= steps; ++i)
    {
        const auto p = curve(a, b, double(i) / steps);
        boxes.push_back({std::min(prev.x, p.x) - dx, std::min(prev.y, p.y) - pad,
                         std::max(prev.x, p.x) + dx, std::max(prev.y, p.y) + pad});
        prev = p;
    }
    return boxes;
}

bool intersects(const Box &box, const std::vector<Box> &others)
{
    return std::any_of(others.begin(), others.end(), [&](const Box &other) { return overlaps(box, other); });
}

bool place_label(Edge &e, const std::vector<Box> &occupied)
{
    Point a{}, b{};
    for (Index i = 1; i < e.path.size(); ++i)
        if (e.path[i].x - e.path[i - 1].x > b.x - a.x)
        {
            a = e.path[i - 1];
            b = e.path[i];
        }
    const double half = text_width(e.label, 9) / 2 + 4;
    if (b.x - a.x < 2 * half + 30)
        return false;
    for (double t : {0.5, 0.38, 0.62})
    {
        auto p = curve(a, b, t);
        p.y -= e.width / 2 + 6;
        if (p.y >= 10 && !intersects({p.x - half, p.y - 10, p.x + half, p.y + 2}, occupied))
        {
            e.label_pos = p;
            return true;
        }
    }
    return false;
}
} // namespace

void route(Graph &g)
{
    std::vector<Box> occupied;
    for (const auto &c : g.cards)
        occupied.push_back({c.pos.x, c.pos.y - 8, c.pos.x + c.width, c.pos.y + c.box_height()});
    for (auto &e : g.edges)
    {
        const auto &src = g.cards[e.from], &dst = g.cards[e.to];
        const Point start{src.pos.x + src.width, src.pos.y + e.offset};
        const Point end{dst.pos.x, dst.pos.y + dst.inputs[e.input].y};
        const double pad = e.width / 2 + 3;
        const auto direct = spans(start, end, pad, true);
        bool clear = start.x < end.x;
        for (Index i = 0; clear && i < g.cards.size(); ++i)
            if (i != e.from && i != e.to && intersects(occupied[i], direct))
                clear = false;
        if (clear)
        {
            e.path = {start, end};
            e.curved = true;
            occupied.insert(occupied.end(), direct.begin(), direct.end());
            continue;
        }
        // A long edge's intermediate lanes reserve space, but need not all
        // become bends. The final column gap is clear across its entire height.
        if (e.curved && e.path.size() >= 2)
        {
            const double last = e.path.back().x;
            const Box run{start.x, start.y - pad, last, start.y + pad};
            const bool free = std::none_of(occupied.begin(), occupied.begin() + g.cards.size(),
                                           [&](const Box &card) { return overlaps(run, card); });
            if (free)
            {
                const double gap = end.x - last;
                const double bend = last + std::min(8., gap / 4);
                const double length = std::min(24., gap / 2);
                e.path = {{bend, start.y}, {bend + length, end.y}};
            }
        }
        e.path.insert(e.path.begin(), start);
        e.path.push_back(end);
        for (Index i = 1; i < e.path.size(); ++i)
        {
            const auto segment = spans(e.path[i - 1], e.path[i], pad, e.curved);
            occupied.insert(occupied.end(), segment.begin(), segment.end());
        }
    }

    std::set<std::pair<Index, Index>> labelled;
    for (auto &e : g.edges)
    {
        const auto key = std::make_pair(e.from, e.output);
        if (e.label.empty() || !e.ribbon() || e.style == Style::Muted || labelled.count(key) || !place_label(e, occupied))
        {
            e.label.clear();
            continue;
        }
        labelled.insert(key);
        const auto p = e.label_pos;
        const double half = text_width(e.label, 9) / 2 + 4;
        occupied.push_back({p.x - half, p.y - 10, p.x + half, p.y + 2});
    }
}
} // namespace graph
