local translator = assert(load(translator_source, "@translator"))()
local ranker = assert(load(ranker_source, "@ranker"))()

local function notifier()
    return {
        connect = function(self, callback)
            self.callback = callback
            return { disconnect = function() end }
        end,
    }
end
local function candidates(items)
    return { iter = function()
        local index = 0
        return function() index = index + 1; return items[index] end
    end }
end
function Candidate(kind, _, _, text, comment)
    return { type = kind, text = text, comment = comment }
end

local function fixture(code)
    local properties = {
        xmjd6_msime_epoch = "19",
        xmjd6_context_features_enabled = "1",
        xmjd6_before_cursor = "\1请记得带好",
    }
    local segment = { start = 0, _end = #code, has_tag = function(_, tag) return tag == "abc" end }
    local context = {
        input = code, composition = { back = function() return segment end },
        property_update_notifier = notifier(), select_notifier = notifier(), commit_notifier = notifier(),
        get_property = function(_, name) return properties[name] or "" end,
        set_property = function(_, name, value) properties[name] = value end,
        get_selected_candidate = function(self) return self.selected end,
    }
    return { engine = { context = context } }, context, segment, properties
end

do
    local env, context, segment, properties = fixture("aabc")
    local queries = {}
    Component = { TableTranslator = function()
        return { query = function(self, code)
            queries[code] = (queries[code] or 0) + 1
            if code == "aabc" then return candidates({ Candidate("table", 0, 4, "正常词") }) end
            if code == "abc" then
                assert(not self.enable_completion, "deletions must query the exact translator")
                return candidates({ Candidate("table", 0, 4, "多键修正"), Candidate("completion", 0, 4, "猜测续码", "x") })
            end
        end }
    end }
    translator.init(env)
    translator.func(context.input, segment, env)
    assert(queries.abc == 1, "duplicate deletion variant queried twice")
    assert(properties.xmjd6_msime_pool:find("\nC\t多键修正\tabc", 1, true), "deleted-key candidate missing")
    assert(not properties.xmjd6_msime_pool:find("猜测续码", 1, true), "completion leaked from a deletion")
    translator.fini(env)
end

local function score(properties, code, rows)
    properties.xmjd6_msime_scores = "msime2\t19\t" .. code .. "\n" .. rows
end

local function filter(env, rows)
    local seen = {}
    yield = function(candidate) seen[#seen + 1] = candidate.text end
    ranker.func(candidates(rows), env)
    return table.concat(seen, "|")
end

do
    local env, context, _, properties = fixture("aabc")
    ranker.init(env)
    local rows = {
        Candidate("completion", 0, 4, "续码词"),
        Candidate("table", 0, 4, "正常词"),
        Candidate("table", 0, 4, "另一个普通词"),
    }
    score(properties, context.input, "L\t续码词\taabc\t-2\t0\nL\t正常词\taabc\t-10\t0\n"
        .. "C\t纠错甲\tabc\t-5\t2\nC\t纠错乙\tabc\t-5.5\t2\nC\t纠错丙\tabc\t-5.6\t2")
    assert(filter(env, rows) == "续码词|纠错甲|纠错乙|正常词|另一个普通词",
        "exact scores, two suggestions and ordinary ordering must all be preserved")
    context.selected = Candidate("context_correction", 0, 4, "纠错乙")
    context.commit_notifier.callback(context)
    local feedback = {}
    for key, value in pairs(env.memory) do
        if key:sub(1, 4) == "fb1_" then feedback[value] = true end
    end
    assert(feedback["0,1"] and feedback["1,0"], "both corrections must receive feedback")
    context.select_notifier.callback(context)
    assert(filter(env, rows) == "续码词|纠错乙|纠错甲|正常词|另一个普通词",
        "learned context must affect a non-tied model score")
    ranker.fini(env)
end

do
    local env, context, _, properties = fixture("gh")
    ranker.init(env)
    properties.xmjd6_msime_short_request = "19\tgh"
    local rows = { Candidate("table", 0, 2, "红") }
    score(properties, "gh", "L\t红\tgh\t-10\t0\nC\t月\tgv\t-5.6\t3")
    for _ = 1, 4 do
        context.selected = Candidate("context_correction", 0, 2, "月")
        context.select_notifier.callback(context)
    end
    assert(filter(env, rows) == "红", "learning must not relax the Windows two-key hard confidence floor")
    score(properties, "gh", "L\t红\tgh\t-10\t0\nC\t月\tgv\t-4.5\t3\nC\t光\tgm\t-5.3\t3")
    assert(filter(env, rows) == "红|月", "two-key mode must still show at most one correction")
    ranker.fini(env)
end
