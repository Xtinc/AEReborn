#include "graph_model.h"
#include <algorithm>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace graph
{
namespace
{
using std::string;
using std::to_string;
// A caller embedding the renderer may have selected a locale with a decimal comma.
struct Svg : std::ostringstream
{
    Svg() { imbue(std::locale::classic()); }
};

string xml(const string &s)
{
    string result;
    for (Index i = 0; i < s.size(); ++i)
    {
        const unsigned char ch = s[i];
        switch (ch)
        {
        case '&': result += "&amp;"; break;
        case '<': result += "&lt;"; break;
        case '>': result += "&gt;"; break;
        case '"': result += "&quot;"; break;
        case '\'': result += "&apos;"; break;
        default:
            if (ch < 32 && ch != '\n' && ch != '\t' && ch != '\r')
                result += "\xEF\xBF\xBD";
            else if (ch == 0xef && (s.compare(i, 3, "\xef\xbf\xbe") == 0 || s.compare(i, 3, "\xef\xbf\xbf") == 0))
            {
                result += "\xEF\xBF\xBD";
                i += 2;
            }
            else
                result += s[i];
        }
    }
    return result;
}

void text(Svg &out, double x, double y, const string &label, const string &style, const char *anchor = nullptr)
{
    out << "<text x=\"" << decimal(x) << "\" y=\"" << decimal(y) << "\" class=\"" << style << "\"";
    if (anchor)
        out << " text-anchor=\"" << anchor << "\"";
    out << ">" << xml(label) << "</text>\n";
}

void tag(Svg &out, double x, double y, const string &label, const string &tone)
{
    const auto width = tag_width(label);
    out << "<g><rect class=\"tag " << tone << "\" x=\"" << decimal(x) << "\" y=\"" << decimal(y)
        << "\" width=\"" << width << "\" height=\"15\" rx=\"7.5\"/>\n";
    text(out, x + width / 2, y + 10.5, label, "tag-label", "middle");
    out << "</g>\n";
}

void ports(Svg &out, const Card &c, bool output)
{
    const auto &ports = output ? c.outputs : c.inputs;
    double last = -20;
    for (Index i = 0; i < ports.size(); ++i)
    {
        const auto &p = ports[i];
        const double height = p.marker_height();
        out << "<g id=\"" << (output ? "output-" : "input-") << c.id << "-" << i << "\"><title>" << xml(p.title)
            << "</title><rect class=\"port " << (p.edges.empty() ? "empty" : "connected") << "\" x=\""
            << (output ? c.width - 4 : 0) << "\" y=\"" << decimal(p.y - height / 2)
            << "\" width=\"4\" height=\"" << decimal(height) << "\" rx=\"1\"/>\n";
        if (output && (p.edges.size() > 1 || ports.size() > 1) && (!c.inputs.empty() || ports.size() == 1))
        {
            const auto label = "Out " + to_string(i);
            const auto left = c.width - 13 - text_width(label, 9);
            for (const double candidate : {p.y + 3, p.y + height / 2 + 6, p.y - height / 2 - 1})
            {
                const double y = std::max(12., std::min(c.height - 4, candidate));
                if (y - last < 11 || std::any_of(c.rows.begin(), c.rows.end(), [&](const Text &row) {
                        return y + 2 > row.y - row.size && y - 9 < row.y + 2 && left < 8 + text_width(row.label, row.size);
                    }))
                    continue;
                text(out, c.width - 10, y, label, "edge-label", "end");
                last = y;
                break;
            }
        }
        out << "</g>\n";
    }
}

void water(Svg &out, const Card &c, const string &rect)
{
    const auto line_start = [&](double y) {
        double start = 0;
        for (const auto &row : c.rows)
            if (y >= row.y - row.size && y <= row.y + 2)
                start = std::max(start, std::min(c.width - 10, 12 + text_width(row.label, row.size)));
        return start;
    };
    const auto y = c.height * (1 - c.fraction), target = c.height / 2;
    out << "<clipPath id=\"water-" << c.id << "\"><rect" << rect << "/></clipPath>\n"
        << "<g clip-path=\"url(#water-" << c.id << ")\">\n";
    if (c.fraction > 0)
        out << "<rect y=\"" << decimal(y) << "\" width=\"" << c.width << "\" height=\"" << decimal(c.height - y)
            << "\" fill=\"" << (c.warning ? "#FDE68A" : "#99F6E4") << "\" fill-opacity=\"0.58\"/>\n";
    if (c.target)
        out << "<path d=\"M" << line_start(target) << " " << target << " H" << c.width << "\" class=\"target\"/>\n";
    if (c.fraction > 0)
        out << "<path d=\"M" << line_start(y) << " " << decimal(std::max(.5, y)) << " H" << c.width
            << "\" class=\"water-line\" stroke=\"" << c.border << "\"/>\n";
    out << "</g>\n";
}

void card(Svg &out, const Card &c)
{
    const auto rect = " width=\"" + decimal(c.width) + "\" height=\"" + decimal(c.height) + "\" rx=\"" +
                      to_string(c.radius()) + "\"";
    out << "<g id=\"node-" << c.id << "\"";
    if (!c.name.empty())
        out << " data-name=\"" << xml(c.name) << "\"";
    out << " transform=\"translate(" << decimal(c.pos.x) << " " << decimal(c.pos.y) << ")\">\n"
        << "<title>" << xml(c.tooltip) << "</title>\n"
        << "<rect" << rect << " fill=\"" << c.fill << "\"/>\n";
    if (c.has_queue)
        water(out, c, rect);
    out << "<rect class=\"card\"" << rect << " stroke=\"" << c.border << "\"/>\n";
    for (const auto &r : c.rows)
        text(out, 8, r.y, r.label, r.style);
    ports(out, c, false);
    ports(out, c, true);
    for (Index i = 0; i < c.queue.size(); ++i)
        text(out, c.width / 2, c.height + 13 + i * 13, c.queue[i], i ? "queue warn-text" : "queue ", "middle");
    if (!c.badge.empty())
        tag(out, 7, -7.5, c.badge, c.tone);
    out << "</g>\n";
}

struct Paint
{
    const char *label, *color;
    double opacity;
};

constexpr Paint paints[] = {
    {"Audio", "#2DD4BF", .5}, {"High priority", "#4385ED", .64}, {"Muted", "#B6C4D5", .65},
    {"Queue warning", "#FDE68A", .55}, {"Suppressed", "#C26A08", 1}, {"Inactive", "#94A3B8", 1},
};

void segment(Svg &out, Point a, Point b, double dy, bool curved)
{
    if (curved)
    {
        const auto mid = decimal((a.x + b.x) / 2);
        out << "C" << mid << " " << decimal(a.y + dy) << " " << mid << " " << decimal(b.y + dy) << " ";
    }
    else
        out << "L";
    out << decimal(b.x) << " " << decimal(b.y + dy);
}

void wire(Svg &out, const Edge &e)
{
    const auto &p = e.path;
    const auto &paint = paints[static_cast<Index>(e.style)];
    const auto half = e.ribbon() ? e.width / 2 : 0;
    out << "<path id=\"edge-" << e.id << "\" d=\"M" << decimal(p.front().x) << " " << decimal(p.front().y - half);
    for (Index i = 1; i < p.size(); ++i)
        segment(out, p[i - 1], p[i], -half, e.curved);
    if (e.ribbon())
    {
        out << "L" << decimal(p.back().x) << " " << decimal(p.back().y + half);
        for (Index i = p.size() - 1; i > 0; --i)
            segment(out, p[i], p[i - 1], half, true);
        out << "Z\" fill=\"" << (e.style == Style::Warm ? "url(#warm)" : paint.color)
            << "\" fill-opacity=\"" << paint.opacity << "\"/>\n";
    }
    else
        out << "\" fill=\"none\" stroke=\"" << paint.color << "\" stroke-width=\"1.5\" stroke-dasharray=\""
            << (e.style == Style::Inactive ? "4,4" : "5,4") << "\" stroke-linejoin=\"round\"/>\n";
}

double legend(Svg &out, const Graph &g)
{
    double x = 0;
    for (Index i = 0; i < sizeof(paints) / sizeof(*paints); ++i)
    {
        const auto style = static_cast<Style>(i);
        if (std::none_of(g.edges.begin(), g.edges.end(), [&](const Edge &e) { return e.style == style; }))
            continue;
        const auto &paint = paints[i];
        out << "<path d=\"M" << x << " 0 h20\" stroke=\"" << paint.color << "\"";
        if (style == Style::Inactive || style == Style::Suppressed)
            out << " stroke-width=\"2\" stroke-dasharray=\"4 3\"/>\n";
        else
            out << " stroke-width=\"6\" opacity=\"" << paint.opacity << "\"/>\n";
        text(out, x + 26, 4, paint.label, "metric");
        x += 42 + text_width(paint.label, 11);
    }
    return x;
}

double detached(Svg &out, const Graph &g, double width, double y)
{
    if (g.detached.empty())
        return 0;
    Svg items;
    double x = 12, row = 33, height = 0;
    for (const auto &b : g.detached)
    {
        if (x > 12 && x + b.width > width - 12)
        {
            x = 12;
            row += height + 20;
            height = 0;
        }
        items << "<g class=\"detached-backend\">\n";
        text(items, x, row, b.type, "backend-label");
        for (Index i = 0; i < b.details.size(); ++i)
            text(items, x, row + (i + 1) * 12, b.details[i], "detail");
        items << "</g>\n";
        height = std::max(height, b.details.size() * 12.);
        x += b.width + 24;
    }
    height += row + 12;
    out << "<g id=\"detached-backends\" transform=\"translate(16 " << decimal(y) << ")\">\n"
        << "<rect width=\"" << width << "\" height=\"" << height
        << "\" rx=\"6\" fill=\"#FFFFFF\" stroke=\"#CBD5E1\" stroke-dasharray=\"4 4\"/>\n";
    text(out, 12, 16, "Detached Backends", "section-title");
    out << items.str() << "</g>\n";
    return height;
}

constexpr char definitions[] = R"svg(<style>
    text {font-family: Inter, "Segoe UI", Arial, sans-serif; fill: #0F172A}
    .brand {font-size:15px;font-weight:700}
    .metric {font-size:11px;fill:#475569}
    .counts {font-size:11px;font-weight:600;fill:#334155}
    .node-title {font-size:12px;font-weight:700}
    .detail,.queue,.slot {font-size:10px;font-weight:400}
    .alert {font-size:10px;font-weight:700;fill:#B91C1C}
    .detail {fill:#475569}
    .edge-label {font-size:9px;font-weight:500;fill:#475569}
    .backend-label,.section-title {font-size:10px;font-weight:700}
    .card {fill:none;stroke-width:1.3}
    .target {fill:none;stroke:#94A3B8;stroke-width:1;stroke-dasharray:4 3}
    .water-line {fill:none;stroke-width:1}
    .port.connected {fill:#8BA4B2}
    .port.empty {fill:#F8FAFC;stroke:#94A3B8;stroke-width:0.8}
    .tag {stroke-width:0.7}
    .tag-label {font-size:9px;font-weight:700}
    .on {fill:#DCFCE7;stroke:#86B69C}
    .ready {fill:#E0EAF4;stroke:#9CB1C5}
    .warn {fill:#FEF3C7;stroke:#D97706}
    .off {fill:#F1F5F9;stroke:#CBD5E1}
    .error {fill:#FEE2E2;stroke:#DC2626}
    .off-text {fill:#53657C}
    .warn-text {fill:#B45309}
    .high-text {fill:#1D4E80;font-weight:700}
</style>
<defs><linearGradient id="warm"><stop stop-color="#2DD4BF"/><stop offset="1" stop-color="#FDE68A"/></linearGradient></defs>
)svg";
} // namespace

std::string draw(const Graph &g)
{
    Svg out, key, footer;
    const double state_x = 28 + text_width("AEReborn", 15);
    const double counts_x = state_x + tag_width(g.state) + 16;
    const auto missed = "MISSED " + to_string(g.missed);
    const double alerts = (g.dirty ? tag_width("PENDING COMMIT") + 7 : 0) + (g.missed ? tag_width(missed) + 7 : 0);
    const double key_width = legend(key, g);
    double width = std::max({g.width + 32, 480., counts_x + text_width(g.counts, 11) + alerts + 32,
                             std::max(key_width, text_width(g.metrics, 11)) + 32});
    for (const auto &b : g.detached)
        width = std::max(width, b.width + 56);
    width = std::ceil(width);
    const auto footer_y = 74 + std::max(34., g.height) + (g.detached.empty() ? 0 : 18);
    const auto legend_y = footer_y + detached(footer, g, width - 32, footer_y) + 16;
    const auto height = std::ceil(legend_y + (key_width ? 31 : 0) + 24);
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << decimal(width) << "\" height=\"" << decimal(height)
        << "\" viewBox=\"0 0 " << decimal(width) << " " << decimal(height)
        << "\" role=\"img\" aria-labelledby=\"graph-title\">\n"
        << "<title id=\"graph-title\">AEReborn audio graph</title>\n" << definitions
        << "<rect width=\"100%\" height=\"100%\" fill=\"#FFFFFF\"/>\n"
        << "<g id=\"engine-header\"><title>" << xml(g.tooltip) << "</title>\n"
        << "<rect width=\"100%\" height=\"58\" fill=\"#F8FAFC\"/>\n"
        << "<path d=\"M0 58 H" << width << "\" stroke=\"#E2E8F0\" stroke-width=\"1\"/>\n";
    text(out, 16, 23, "AEReborn", "brand");
    tag(out, state_x, 10, g.state, g.state == "RUNNING" ? "on" : g.state == "READY" ? "ready" : "off");
    text(out, counts_x, 22, g.counts, "counts");
    text(out, 16, 44, g.metrics, "metric");
    if (g.dirty)
        tag(out, width - alerts - 9, 10, "PENDING COMMIT", "warn");
    if (g.missed)
        tag(out, width - tag_width(missed) - 16, 10, missed, "error");
    out << "</g>\n<g id=\"topology\" transform=\"translate(16 74)\">\n";
    for (bool ribbon : {false, true})
        for (const auto &e : g.edges)
            if (e.ribbon() == ribbon)
                wire(out, e);
    for (const auto &e : g.edges)
        if (!e.label.empty())
            text(out, e.label_pos.x, e.label_pos.y, e.label, "edge-label", "middle");
    if (g.cards.empty())
        text(out, 0, 22, "No graph nodes", "detail");
    for (const auto &c : g.cards)
        card(out, c);
    out << "</g>\n" << footer.str();
    if (key_width)
        out << "<g id=\"legend\" transform=\"translate(16 " << decimal(legend_y + 15) << ")\">\n"
            << "<path d=\"M0 -15 H" << width - 32 << "\" stroke=\"#E2E8F0\"/>\n" << key.str() << "</g>\n";
    const auto now = std::time(nullptr);
    Svg stamp;
    stamp << "Generated by AEReborn v" << AEREBORN_VERSION << " · "
          << std::put_time(std::gmtime(&now), "%Y-%m-%d %H:%M:%S UTC");
    text(out, width - 16, height - 12, stamp.str(), "metric", "end");
    return out.str() + "</svg>\n";
}
} // namespace graph
