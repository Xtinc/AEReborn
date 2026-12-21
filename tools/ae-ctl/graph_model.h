#ifndef AEREBORN_AE_CTL_GRAPH_MODEL_H
#define AEREBORN_AE_CTL_GRAPH_MODEL_H

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace graph
{

using Id = std::uint64_t;
using Index = std::size_t;
using Lines = std::vector<std::string>;

struct Point
{
    double x = 0, y = 0;
};

struct Text
{
    std::string label, style;
    double y = 0;
    int size = 10;
};

struct Port
{
    std::string title;
    double y = 0, height = 0;
    std::vector<Index> edges;

    double marker_height() const { return std::max(7., height); }
};

struct Card
{
    Id id = 0;
    std::string name, title, tooltip, badge, tone, fill, border;
    bool active = false, hub = false, has_queue = false, target = false, warning = false;
    double fraction = 0;
    Point pos;
    double width = 0, height = 0;
    std::vector<Text> rows;
    Lines queue;
    std::vector<Port> inputs, outputs;

    int radius() const { return has_queue || hub ? 8 : 6; }
    double box_height() const { return height + (queue.empty() ? 0 : queue.size() * 13 + 5); }
};

enum class Style { Audio, Priority, Muted, Warm, Suppressed, Inactive };

struct Edge
{
    Id id = 0;
    Index from = 0, output = 0, to = 0, input = 0;
    Style style = Style::Audio;
    bool in_plan = false;
    double width = 0;
    double offset = 0; // Local output branch center, relative to the card top.
    std::vector<Point> path;
    bool curved = true;
    std::string label;
    Point label_pos;

    bool ribbon() const { return style != Style::Inactive && style != Style::Suppressed; }
};

struct Backend
{
    std::string type;
    Lines details;
    double width = 0;
};

struct Graph
{
    std::string state, metrics, counts, tooltip;
    bool dirty = false;
    Id missed = 0;
    double width = 0, height = 0;
    std::vector<Card> cards;
    std::vector<Edge> edges;
    std::vector<Backend> detached;
};

std::string decimal(double value, int precision = 2, bool trim = true);
double text_width(const std::string &label, int size);
inline double tag_width(const std::string &label) { return text_width(label, 9) + 12; }

void arrange(Graph &graph);
void route(Graph &graph);
std::string draw(const Graph &graph);

} // namespace graph
#endif
