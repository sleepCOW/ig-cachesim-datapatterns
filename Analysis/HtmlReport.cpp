#include "Analysis/Report.h"

namespace CacheSimAnalysis
{
  std::string ReportHtml(const Model& model, const ReportOptions& options)
  {
    JsonWriter json(false);
    WriteReportJson(json, model, options, true);
    return "<!doctype html><html><head><meta charset=\"utf-8\"><title>CacheSim report</title></head><body><pre id=\"data\"></pre>"
           "<script id=\"report-data\" type=\"application/json\">" + json.Text() + "</script></body></html>\n";
  }
}
