# Clean-room MIT ECDICT asset builder for ZenCrop.
# Source: https://github.com/skywind3000/ECDICT (MIT License)
# Output: assets/dict/ecdict.csv.gz (3-column UTF-8 CSV: word,phonetic,translation)

param(
    [string]$OutputPath = (Join-Path (Split-Path $PSScriptRoot -Parent) "assets\dict\ecdict.csv.gz"),
    [int]$MaxFreqRank = 45000
)

$ErrorActionPreference = "Stop"

$sourceUrl = "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv"
$tempCsv = Join-Path $env:TEMP ("zencrop_ecdict_" + [guid]::NewGuid().ToString("N") + ".csv")
$outDir = Split-Path $OutputPath -Parent
if (!(Test-Path -LiteralPath $outDir)) {
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
}

try {
    Write-Host "Downloading upstream MIT ECDICT from $sourceUrl ..."
    $client = [System.Net.Http.HttpClient]::new()
    $client.Timeout = [TimeSpan]::FromMinutes(5)
    $client.DefaultRequestHeaders.Add("User-Agent", "ZenCrop-DictBuilder/1.0")
    try {
        $resp = $client.GetAsync($sourceUrl, [System.Net.Http.HttpCompletionOption]::ResponseHeadersRead).GetAwaiter().GetResult()
        $resp.EnsureSuccessStatusCode() | Out-Null
        $inStream = $resp.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
        $fs = [System.IO.File]::Create($tempCsv)
        try {
            $inStream.CopyTo($fs)
        } finally {
            $fs.Dispose()
            $inStream.Dispose()
        }
    } finally {
        $client.Dispose()
    }

    Write-Host "Filtering high-frequency English words..."
    # Use a small inline C# CSV parser for speed (~1s for 770k rows).
    Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Text;

public static class EcdictFilter {
    static List<string> ParseCsvLine(string line) {
        var fields = new List<string>(14);
        int i = 0;
        int n = line.Length;
        while (i <= n) {
            if (i < n && line[i] == '"') {
                i++;
                var sb = new StringBuilder();
                while (i < n) {
                    if (line[i] == '"') {
                        if (i + 1 < n && line[i + 1] == '"') {
                            sb.Append('"');
                            i += 2;
                        } else {
                            i++;
                            break;
                        }
                    } else {
                        sb.Append(line[i++]);
                    }
                }
                fields.Add(sb.ToString());
                if (i < n && line[i] == ',') i++;
                else break;
            } else {
                int start = i;
                while (i < n && line[i] != ',') i++;
                fields.Add(line.Substring(start, i - start));
                if (i < n && line[i] == ',') i++;
                else break;
            }
        }
        return fields;
    }

    static bool IsSingleWord(string w) {
        if (string.IsNullOrEmpty(w) || w.Length > 45) return false;
        bool hasLetter = false;
        foreach (char c in w) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) hasLetter = true;
            else if (c == '-' || c == '\'') continue;
            else return false;
        }
        return hasLetter;
    }

    static string CsvEscape(string s) {
        if (s.IndexOfAny(new[] { ',', '"', '\n', '\r' }) < 0) return s;
        return "\"" + s.Replace("\"", "\"\"") + "\"";
    }

    public static int Build(string inputCsv, string outputGz, int maxRank) {
        var map = new SortedDictionary<string, Tuple<string, string>>(StringComparer.Ordinal);
        using (var reader = new StreamReader(inputCsv, Encoding.UTF8)) {
            string header = reader.ReadLine(); // word,phonetic,definition,translation,pos,collins,oxford,tag,bnc,frq,exchange,detail,audio
            string line;
            while ((line = reader.ReadLine()) != null) {
                if (line.Length == 0) continue;
                var cols = ParseCsvLine(line);
                if (cols.Count < 10) continue;
                string word = cols[0].Trim();
                if (!IsSingleWord(word)) continue;
                string translation = cols[3].Trim();
                if (translation.Length == 0) continue;
                string phonetic = cols[1].Trim();
                int collins = 0, oxford = 0, bnc = 0, frq = 0;
                int.TryParse(cols[5].Trim(), out collins);
                int.TryParse(cols[6].Trim(), out oxford);
                string tag = cols[7].Trim();
                int.TryParse(cols[8].Trim(), out bnc);
                int.TryParse(cols[9].Trim(), out frq);

                bool keep = (collins >= 1) || (oxford == 1) || (tag.Length > 0) ||
                            (bnc > 0 && bnc <= maxRank) || (frq > 0 && frq <= maxRank);
                if (!keep) continue;

                string key = word.ToLowerInvariant();
                if (map.ContainsKey(key)) continue;
                string cleanTrans = translation.Replace("\\n", "\n").Replace("\r", "").Trim();
                if (cleanTrans.Length == 0) continue;
                map[key] = Tuple.Create(phonetic, cleanTrans);
            }
        }

        using (var fs = File.Create(outputGz))
        using (var gz = new GZipStream(fs, CompressionLevel.Optimal))
        using (var writer = new StreamWriter(gz, new UTF8Encoding(false))) {
            writer.NewLine = "\n";
            writer.WriteLine("# ZenCrop Offline English-Chinese Dictionary (derived from skywind3000/ECDICT, MIT License)");
            foreach (var kv in map) {
                writer.Write(CsvEscape(kv.Key));
                writer.Write(',');
                writer.Write(CsvEscape(kv.Value.Item1));
                writer.Write(',');
                writer.WriteLine(CsvEscape(kv.Value.Item2));
            }
        }
        return map.Count;
    }
}
"@

    $count = [EcdictFilter]::Build($tempCsv, $OutputPath, $MaxFreqRank)
    $fi = Get-Item -LiteralPath $OutputPath
    Write-Host ("Built {0}: {1} entries, {2:N0} bytes ({3:N2} MB)" -f $OutputPath, $count, $fi.Length, ($fi.Length / 1MB))
} finally {
    Remove-Item -LiteralPath $tempCsv -Force -ErrorAction SilentlyContinue
}
