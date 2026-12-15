// The HiveMind: watches how players and Expansion AI bots fight, remembers it in brain.json,
// and tunes every newly spawned patrol bot from what it has learned. Server side only.

class AFHiveMind
{
	protected static ref AFHiveMind s_Instance;
	protected static const int PANEL_COLUMNS = 74;
	// Panel RPCs a client may send: one request per 0.5 s, one admin command per 0.3 s.
	protected static const float RPC_REQUEST_GAP = 0.5;
	protected static const float RPC_COMMAND_GAP = 0.3;
	protected static const float RPC_REFUSAL_LOG_GAP = 30;

	ref AFHM_Config m_Config;
	ref AFHM_Brain m_Brain;

	protected float m_LastEvolve;
	protected float m_LastSave;
	protected float m_LastPresence;
	protected float m_NewEvidence;
	// New fights since the last evolve step, per player id.
	protected ref map<string, float> m_NewByPlayer = new map<string, float>;
	protected bool m_Dirty;
	protected ref array<string> m_Recent = new array<string>;
	// When each player last sent a panel request / admin command / had a refusal logged.
	protected ref map<string, float> m_RpcLastRequest = new map<string, float>;
	protected ref map<string, float> m_RpcLastCommand = new map<string, float>;
	protected ref map<string, float> m_RpcLastRefusal = new map<string, float>;
	// Reused for the player list, so a bot spawn does not allocate a new array.
	protected ref array<Man> m_ScratchPlayers = new array<Man>;
	protected bool m_ConfigLoaded;
	// config.json could not be read the last time it was tried: nothing is written to it.
	protected bool m_ConfigBroken;

	static AFHiveMind Get()
	{
		if (!s_Instance && GetGame() && GetGame().IsServer())
		{
			s_Instance = new AFHiveMind();
			s_Instance.Start();
		}
		return s_Instance;
	}

	protected void Start()
	{
		if (!FileExist(AFHM_Const.DIR))
			MakeDirectory(AFHM_Const.DIR);

		LoadConfig();
		LoadBrain();
		AFHM_Loadouts.WriteDefaults();

		float now = GetGame().GetTickTime();
		m_LastEvolve = now;
		m_LastSave = now;
		m_LastPresence = now;

		GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(Tick, 15000, true);
		AFHM_Util.Log("awake: generation " + m_Brain.Generation.ToString() + ", difficulty " + AFHM_Util.F(m_Brain.Difficulty) + ", lifetime " + m_Brain.TotalBotsKilled.ToString() + " bots lost / " + m_Brain.TotalPlayersKilled.ToString() + " players killed");
	}

	// ------------------------------------------------------------------ files

	// Reads config.json. True when the file was read (or created with the defaults). When the
	// file cannot be read (a typo, a missing comma), the settings already in use are kept and
	// nothing is written to the file until it reads again, so one mistake never wipes the
	// admin list, the webhook or the tuning. At the very first start the defaults are used.
	bool LoadConfig()
	{
		AFHM_Config cfg = new AFHM_Config();
		string err;
		if (FileExist(AFHM_Const.CONFIG_PATH))
		{
			if (!JsonFileLoader<AFHM_Config>.LoadFile(AFHM_Const.CONFIG_PATH, cfg, err))
			{
				m_ConfigBroken = true;
				if (m_Config)
				{
					AFHM_Util.Log("config.json could not be read (" + err + "); keeping the settings in use until it is fixed. The file is not changed.");
					return false;
				}
				AFHM_Util.Log("config.json could not be read (" + err + "); using the defaults until it is fixed. The file is not changed.");
				cfg = new AFHM_Config();
				err = "";
			}
			else
			{
				if (m_ConfigBroken)
					AFHM_Util.Log("config.json reads again; its settings are in use");
				m_ConfigBroken = false;
			}
		}
		else
		{
			JsonFileLoader<AFHM_Config>.SaveFile(AFHM_Const.CONFIG_PATH, cfg, err);
		}
		if (!cfg.Admins)
			cfg.Admins = new array<string>;
		if (!cfg.BountyCommon)
			cfg.BountyCommon = new array<string>;
		if (!cfg.BountyRare)
			cfg.BountyRare = new array<string>;
		if (cfg.ZoneSize < 50)
			cfg.ZoneSize = 50;
		if (cfg.MemoryHalfLifeHours <= 0)
			cfg.MemoryHalfLifeHours = 72;
		if (cfg.PinnedDifficulty > 1)
			cfg.PinnedDifficulty = 1;
		if (cfg.HotZoneExtraBotsMax < 0)
			cfg.HotZoneExtraBotsMax = 0;
		// Bring an older config.json up to date. 0.4.0: the per-player boost is off by default;
		// a file still holding the old default (0.2) gets the new one, a value the admin chose
		// (anything else) is kept.
		if (cfg.ConfigVersion < 2)
		{
			if (Math.AbsFloat(cfg.PlayerOffsetMax - 0.2) < 0.001)
			{
				cfg.PlayerOffsetMax = 0;
				AFHM_Util.Log("config.json: PlayerOffsetMax set from 0.2 to the new default 0 (difficulty follows the community, not one player)");
			}
			cfg.ConfigVersion = 2;
		}
		m_Config = cfg;
		// Write it back once at start-up: a config.json from an older version gains the new
		// settings, with their defaults, while every value the admin set is kept. The re-reads at
		// each evolve step do not rewrite the file again.
		if (!m_ConfigLoaded && !m_ConfigBroken && FileExist(AFHM_Const.CONFIG_PATH) && !err)
			JsonFileLoader<AFHM_Config>.SaveFile(AFHM_Const.CONFIG_PATH, cfg, err);
		m_ConfigLoaded = true;
		return !m_ConfigBroken;
	}

	// Stores what the F10 buttons change (Frozen and PinnedDifficulty) in config.json. Only
	// those two values are written: the file is read first and everything else in it is kept as
	// it is on disk, so edits an admin saved but has not reloaded yet are never overwritten.
	// Nothing is written while the file cannot be read.
	void SaveConfig()
	{
		string err;
		AFHM_Config onDisk = new AFHM_Config();
		if (FileExist(AFHM_Const.CONFIG_PATH) && !JsonFileLoader<AFHM_Config>.LoadFile(AFHM_Const.CONFIG_PATH, onDisk, err))
		{
			m_ConfigBroken = true;
			AFHM_Util.Log("config.json could not be read (" + err + "), so the admin change (frozen " + m_Config.Frozen.ToString() + ", pinned " + AFHM_Util.F(m_Config.PinnedDifficulty) + ") is in use but not saved; fix the file and click again");
			return;
		}
		onDisk.Frozen = m_Config.Frozen;
		onDisk.PinnedDifficulty = m_Config.PinnedDifficulty;
		if (!JsonFileLoader<AFHM_Config>.SaveFile(AFHM_Const.CONFIG_PATH, onDisk, err))
			AFHM_Util.Log("config.json could not be written: " + err);
	}

	// Writes every setting in use to config.json (the test missions use it). Not used by the
	// F10 buttons, which only store their own two values (SaveConfig).
	void WriteWholeConfig()
	{
		if (m_ConfigBroken)
		{
			AFHM_Util.Log("config.json has an error, so it was not overwritten");
			return;
		}
		string err;
		if (!JsonFileLoader<AFHM_Config>.SaveFile(AFHM_Const.CONFIG_PATH, m_Config, err))
			AFHM_Util.Log("config.json could not be written: " + err);
	}

	// Reads brain.json. When it is missing or cannot be read, the HiveMind does not start from
	// nothing if it can help it: it tries the copy a save left half-way (brain.json.tmp), then
	// the newest daily backup. An unreadable brain.json is kept as brain_<time>.json.broken.
	void LoadBrain()
	{
		AFHM_Brain brain;
		string from;
		bool hadFile = FileExist(AFHM_Const.BRAIN_PATH);
		if (hadFile)
		{
			brain = ReadBrain(AFHM_Const.BRAIN_PATH);
			if (brain)
			{
				from = "brain.json";
			}
			else
			{
				string stamp = AFHM_Util.Now();
				stamp.Replace(":", "-");
				stamp.Replace(" ", "_");
				string broken = AFHM_Const.DIR + "/brain_" + stamp + ".json.broken";
				if (CopyFile(AFHM_Const.BRAIN_PATH, broken))
					AFHM_Util.Log("brain.json could not be read; kept as " + broken);
				else
					AFHM_Util.Log("brain.json could not be read, and a copy could not be kept; copy it somewhere safe before the next save if you want to inspect it");
			}
		}
		if (!brain && FileExist(AFHM_Const.BRAIN_TMP_PATH))
		{
			brain = ReadBrain(AFHM_Const.BRAIN_TMP_PATH);
			if (brain)
				from = "brain.json.tmp (a save that did not finish)";
		}
		// Only when brain.json was there but unreadable: deleting brain.json on purpose still
		// starts the brain over, as the server guide says.
		if (!brain && hadFile)
		{
			string newest = NewestBackup();
			if (newest != "")
			{
				brain = ReadBrain(AFHM_Const.BACKUP_DIR + "/" + newest);
				if (brain)
					from = "the backup " + newest;
			}
		}
		bool restored = brain != null && from != "brain.json";
		if (!brain)
		{
			brain = new AFHM_Brain();
			if (hadFile)
				AFHM_Util.Log("no readable brain or backup was found; starting with an empty brain");
		}
		brain.Validate();
		m_Brain = brain;
		if (restored)
		{
			AFHM_Util.Log("brain restored from " + from);
			// Put it back in place now, so the next start reads it directly.
			WriteBrain();
		}
	}

	// One brain file read, or null when it is not there or cannot be read.
	protected AFHM_Brain ReadBrain(string path)
	{
		if (!FileExist(path))
			return null;
		AFHM_Brain brain = new AFHM_Brain();
		string err;
		if (!JsonFileLoader<AFHM_Brain>.LoadFile(path, brain, err))
		{
			AFHM_Util.Log("could not read " + path + " (" + err + ")");
			return null;
		}
		return brain;
	}

	// The newest daily backup's file name (brain_YYYY-MM-DD.json), or "" when there is none.
	protected string NewestBackup()
	{
		string newest = "";
		string name;
		FileAttr attr;
		FindFileHandle find = FindFile(AFHM_Const.BACKUP_DIR + "/brain_*.json", name, attr, FindFileFlags.ALL);
		if (!find)
			return newest;
		// The names hold the date (brain_YYYY-MM-DD.json), so sorted the newest is last.
		array<string> names = new array<string>;
		names.Insert(name);
		while (FindNextFile(find, name, attr))
			names.Insert(name);
		CloseFindFile(find);
		names.Sort();
		newest = names[names.Count() - 1];
		return newest;
	}

	// Writes brain.json safely: first to brain.json.tmp, which is read back to prove it is whole,
	// and only then copied over brain.json. A crash or a full disk during the write leaves the
	// old brain.json untouched. True when brain.json now holds the current brain.
	protected bool WriteBrain()
	{
		string err;
		if (!JsonFileLoader<AFHM_Brain>.SaveFile(AFHM_Const.BRAIN_TMP_PATH, m_Brain, err))
		{
			AFHM_Util.Log("brain.json.tmp could not be written (" + err + "); brain.json was left as it was");
			return false;
		}
		if (!ReadBrain(AFHM_Const.BRAIN_TMP_PATH))
		{
			AFHM_Util.Log("brain.json.tmp did not read back whole; brain.json was left as it was");
			return false;
		}
		if (FileExist(AFHM_Const.BRAIN_PATH))
			DeleteFile(AFHM_Const.BRAIN_PATH);
		if (!CopyFile(AFHM_Const.BRAIN_TMP_PATH, AFHM_Const.BRAIN_PATH))
		{
			// brain.json.tmp is whole and is read at the next start (see LoadBrain).
			AFHM_Util.Log("brain.json could not be replaced; the brain is safe in brain.json.tmp");
			return false;
		}
		DeleteFile(AFHM_Const.BRAIN_TMP_PATH);
		return true;
	}

	void Save()
	{
		m_Brain.LastUpdated = AFHM_Util.Now();
		if (WriteBrain())
			Backup();

		FileHandle f = OpenFile(AFHM_Const.REPORT_PATH, FileMode.WRITE);
		if (f != 0)
		{
			array<string> lines = BuildReport(true);
			foreach (string line: lines)
				FPrintln(f, line);
			CloseFile(f);
		}
		m_Dirty = false;
		m_LastSave = GetGame().GetTickTime();
	}

	// One copy of brain.json per day in AFHiveMind\backups, the newest BACKUPS_KEPT kept.
	// To roll back: stop the server and copy a backup over brain.json.
	protected void Backup()
	{
		if (!FileExist(AFHM_Const.BACKUP_DIR))
			MakeDirectory(AFHM_Const.BACKUP_DIR);
		string today = AFHM_Const.BACKUP_DIR + "/brain_" + AFHM_Util.Now().Substring(0, 10) + ".json";
		if (FileExist(today))
			return;
		CopyFile(AFHM_Const.BRAIN_PATH, today);

		array<string> names = new array<string>;
		string name;
		FileAttr attr;
		FindFileHandle find = FindFile(AFHM_Const.BACKUP_DIR + "/brain_*.json", name, attr, FindFileFlags.ALL);
		if (find)
		{
			names.Insert(name);
			while (FindNextFile(find, name, attr))
				names.Insert(name);
			CloseFindFile(find);
		}
		names.Sort();
		for (int i = 0; i < names.Count() - AFHM_Const.BACKUPS_KEPT; i++)
			DeleteFile(AFHM_Const.BACKUP_DIR + "/" + names[i]);
	}

	// ------------------------------------------------------------------ clock

	void Tick()
	{
		float now = GetGame().GetTickTime();

		if (now - m_LastPresence >= 60)
		{
			m_LastPresence = now;
			SamplePresence();
			PruneRpcStamps(m_RpcLastRequest, now);
			PruneRpcStamps(m_RpcLastCommand, now);
			PruneRpcStamps(m_RpcLastRefusal, now);
		}

		if (now - m_LastEvolve >= m_Config.EvolveIntervalSeconds)
			Evolve();
		else if (m_Dirty && now - m_LastSave >= m_Config.SaveIntervalSeconds)
			Save();
	}

	protected void SamplePresence()
	{
		if (m_Config.Frozen)
			return;
		m_ScratchPlayers.Clear();
		GetGame().GetPlayers(m_ScratchPlayers);
		foreach (Man man: m_ScratchPlayers)
		{
			PlayerBase pb = PlayerBase.Cast(man);
			if (!pb || pb.IsAI() || !pb.IsAlive())
				continue;
			GetZone(pb.GetPosition()).Presence += 1;
			m_Dirty = true;
		}
	}

	// ------------------------------------------------------------------ learning

	// One step of learning: forget a little, compare the win rate with the target, shift difficulty.
	void Evolve()
	{
		m_LastEvolve = GetGame().GetTickTime();

		LoadConfig();
		if (!m_Config.Enabled)
			return;

		// Fade by real time since the last fade, so days the server was down count as well.
		int stamp = ExpansionStatic.GetTimestamp(true);
		if (m_Config.Frozen)
		{
			// Frozen: time stands still for its memory, so nothing fades while it is frozen.
			m_Brain.LastFadeTimestamp = stamp;
			m_NewEvidence = 0;
			m_NewByPlayer.Clear();
			RefreshInsights();
			Save();
			return;
		}
		if (m_Brain.LastFadeTimestamp <= 0 || stamp < m_Brain.LastFadeTimestamp)
			m_Brain.LastFadeTimestamp = stamp;
		float hours = (stamp - m_Brain.LastFadeTimestamp) / 3600.0;
		m_Brain.LastFadeTimestamp = stamp;
		Decay(Math.Pow(0.5, hours / m_Config.MemoryHalfLifeHours));

		float wins;
		float losses;
		int players;
		float counted = CountedFights(wins, losses, players);
		float winRate = WinRate(wins, losses);
		float before = m_Brain.Difficulty;

		if (m_Config.PinnedDifficulty >= 0)
		{
			m_Brain.Difficulty = Math.Clamp(m_Config.PinnedDifficulty, 0, 1);
		}
		else if (counted >= m_Config.DifficultyMinFights && m_NewEvidence > 0)
		{
			// Little new evidence moves it a little; ten or more fights move it the full step.
			float weight = Math.Clamp(CountedNewFights() / 10, 0, 1);
			// A win rate 20 points or more off the target counts as a full miss.
			float miss = Math.Clamp((winRate - m_Config.TargetPlayerWinRate) / 0.2, -1, 1);
			m_Brain.Difficulty = Math.Clamp(before + m_Config.LearnRate * weight * miss, 0, 1);
		}
		m_NewEvidence = 0;
		m_NewByPlayer.Clear();
		m_Brain.Generation++;

		BuildInsights(winRate, counted, players);

		if (Math.AbsFloat(m_Brain.Difficulty - before) > 0.004)
			AFHM_Util.Log("generation " + m_Brain.Generation.ToString() + ": players win " + AFHM_Util.Pct(winRate) + " of " + AFHM_Util.F(counted, 1) + " counted fights from " + players.ToString() + " players (target " + AFHM_Util.Pct(m_Config.TargetPlayerWinRate) + "), difficulty " + AFHM_Util.F(before) + " -> " + AFHM_Util.F(m_Brain.Difficulty));

		AFHM_Announcer.Check(this);
		Save();
	}

	protected void Decay(float keep)
	{
		if (keep >= 1)
			return;

		m_Brain.BotsKilledByPlayers *= keep;
		m_Brain.PlayersKilledByBots *= keep;
		m_Brain.HitsOnBots *= keep;
		m_Brain.HeadHitsOnBots *= keep;
		m_Brain.HitsOnPlayers *= keep;
		m_Brain.LongKills *= keep;
		m_Brain.CloseKills *= keep;
		m_Brain.NightFights *= keep;

		for (int h = 0; h < m_Brain.HourActivity.Count(); h++)
			m_Brain.HourActivity[h] = m_Brain.HourActivity[h] * keep;

		// Entries that have faded to nothing are dropped so the file does not grow for ever.
		array<string> gone = new array<string>;
		foreach (string wName, float wCount: m_Brain.Weapons)
		{
			if (wCount * keep < 0.05)
				gone.Insert(wName);
		}
		foreach (string wGone: gone)
			m_Brain.Weapons.Remove(wGone);
		array<string> wKeys = m_Brain.Weapons.GetKeyArray();
		foreach (string wKey: wKeys)
			m_Brain.Weapons.Set(wKey, m_Brain.Weapons.Get(wKey) * keep);

		gone.Clear();
		foreach (string zName, AFHM_ZoneStats zone: m_Brain.Zones)
		{
			zone.BotsKilled *= keep;
			zone.PlayersKilled *= keep;
			zone.Presence *= keep;
			if (zone.BotsKilled + zone.PlayersKilled + zone.Presence < 0.05)
				gone.Insert(zName);
		}
		foreach (string zGone: gone)
			m_Brain.Zones.Remove(zGone);

		gone.Clear();
		foreach (string pId, AFHM_PlayerStats ps: m_Brain.Players)
		{
			ps.BotsKilled *= keep;
			ps.DeathsToBots *= keep;
			ps.HeadshotKills *= keep;
			if (ps.BotsKilled + ps.DeathsToBots < 0.05)
				gone.Insert(pId);
		}
		foreach (string pGone: gone)
			m_Brain.Players.Remove(pGone);
	}

	// The fights that set the global difficulty: every player's remembered fights, but no player
	// counting for more than PlayerFightsCap of them, so one strong player cannot set it alone.
	// A capped player keeps their own win rate, only with fewer fights behind it.
	float CountedFights(out float wins, out float losses, out int players)
	{
		wins = 0;
		losses = 0;
		players = 0;
		foreach (string id, AFHM_PlayerStats ps: m_Brain.Players)
		{
			float n = ps.BotsKilled + ps.DeathsToBots;
			if (n <= 0)
				continue;
			float f = 1;
			if (m_Config.PlayerFightsCap > 0 && n > m_Config.PlayerFightsCap)
				f = m_Config.PlayerFightsCap / n;
			wins += ps.BotsKilled * f;
			losses += ps.DeathsToBots * f;
			if (n >= 0.5)
				players++;
		}
		return wins + losses;
	}

	// New fights since the last evolve step, no player adding more than PlayerFightsPerStepMax.
	protected float CountedNewFights()
	{
		float total;
		foreach (string id, float n: m_NewByPlayer)
		{
			if (m_Config.PlayerFightsPerStepMax > 0)
				total += Math.Min(n, m_Config.PlayerFightsPerStepMax);
			else
				total += n;
		}
		return total;
	}

	static string PlayerId(PlayerBase player)
	{
		if (player && player.GetIdentity())
			return player.GetIdentity().GetPlainId();
		return "offline";
	}

	protected void NoteNewFight(PlayerBase player)
	{
		m_NewEvidence += 1;
		string id = PlayerId(player);
		float n;
		m_NewByPlayer.Find(id, n);
		m_NewByPlayer.Set(id, n + 1);
	}

	// Win rate pulled towards the target until there is real evidence.
	float WinRate(float botsKilled, float playersKilled)
	{
		float prior = 4;
		return (botsKilled + prior * m_Config.TargetPlayerWinRate) / (botsKilled + playersKilled + prior);
	}

	// How players fight, from -1 (all close-range kills) to +1 (all long-range kills).
	// Mid-range kills pull it towards 0, and two imagined mid-range kills keep a handful of
	// fights from deciding it.
	float Style()
	{
		return (m_Brain.LongKills - m_Brain.CloseKills) / (m_Brain.BotsKilledByPlayers + 2);
	}

	// 0 while the style is within +-0.25 of neutral, rising to 1 at a clear +-1.
	float StyleStrength()
	{
		if (m_Brain.BotsKilledByPlayers < m_Config.MinSamples)
			return 0;
		return Math.Clamp((Math.AbsFloat(Style()) - 0.25) / 0.75, 0, 1);
	}

	float RoleShare()
	{
		return Math.Clamp(StyleStrength() * m_Config.RoleShareMax, 0, 1);
	}

	float HearingScale()
	{
		float s = StyleStrength();
		if (Style() > 0)
			return Math.Lerp(1, m_Config.HearingWiderMax, s);
		return Math.Lerp(1, m_Config.HearingNarrowerMin, s);
	}

	float FlankScale()
	{
		float s = StyleStrength();
		if (Style() > 0)
			return Math.Lerp(1, m_Config.FlankWiderMax, s);
		return Math.Lerp(1, m_Config.FlankNarrowerMin, s);
	}

	// Difficulty 0..1 to a multiplier: lo at 0, 1 at 0.5, hi at 1.
	static float ScaleFor(float difficulty, float lo, float hi)
	{
		if (difficulty < 0.5)
			return Math.Lerp(lo, 1, difficulty * 2);
		return Math.Lerp(1, hi, (difficulty - 0.5) * 2);
	}

	string ZoneKey(vector pos)
	{
		int gx = Math.Floor(pos[0] / m_Config.ZoneSize);
		int gz = Math.Floor(pos[2] / m_Config.ZoneSize);
		return gx.ToString() + "_" + gz.ToString();
	}

	// "9_20" with 500 m zones -> "4750 / 10250" (the zone's middle on the map).
	string ZoneLabel(string key)
	{
		array<string> parts = new array<string>;
		key.Split("_", parts);
		if (parts.Count() != 2)
			return key;
		int cx = (parts[0].ToInt() + 0.5) * m_Config.ZoneSize;
		int cz = (parts[1].ToInt() + 0.5) * m_Config.ZoneSize;
		return cx.ToString() + " / " + cz.ToString();
	}

	// The same label for a position, without building the key and splitting it again.
	string ZoneLabelAt(vector pos)
	{
		int gx = Math.Floor(pos[0] / m_Config.ZoneSize);
		int gz = Math.Floor(pos[2] / m_Config.ZoneSize);
		int cx = (gx + 0.5) * m_Config.ZoneSize;
		int cz = (gz + 0.5) * m_Config.ZoneSize;
		return cx.ToString() + " / " + cz.ToString();
	}

	// The middle of a zone, from its key.
	vector ZoneCentre(string key)
	{
		array<string> parts = new array<string>;
		key.Split("_", parts);
		if (parts.Count() != 2)
			return vector.Zero;
		return Vector((parts[0].ToInt() + 0.5) * m_Config.ZoneSize, 0, (parts[1].ToInt() + 0.5) * m_Config.ZoneSize);
	}

	AFHM_ZoneStats GetZone(vector pos)
	{
		string key = ZoneKey(pos);
		AFHM_ZoneStats zone;
		if (!m_Brain.Zones.Find(key, zone))
		{
			zone = new AFHM_ZoneStats();
			m_Brain.Zones.Insert(key, zone);
		}
		return zone;
	}

	AFHM_PlayerStats GetPlayerStats(PlayerBase player)
	{
		string id = PlayerId(player);
		string name = "Offline player";
		PlayerIdentity identity = player.GetIdentity();
		if (identity)
			name = identity.GetName();
		AFHM_PlayerStats ps;
		if (!m_Brain.Players.Find(id, ps))
		{
			ps = new AFHM_PlayerStats();
			m_Brain.Players.Insert(id, ps);
		}
		// A player picks their own name: keep it clean for the JSON file, the report lines and the log.
		if (ps.Name != name)
			ps.Name = AFHM_Util.Clean(name, 32);
		return ps;
	}

	protected void NoteHour()
	{
		int y, mo, d, h, mi;
		GetGame().GetWorld().GetDate(y, mo, d, h, mi);
		if (h >= 0 && h < 24)
			m_Brain.HourActivity[h] = m_Brain.HourActivity[h] + 1;
	}

	// ------------------------------------------------------------------ what it observes

	void RecordBotKilled(PlayerBase bot, PlayerBase killer, EntityAI source)
	{
		if (!m_Config.Enabled)
			return;
		if (m_Config.Frozen)
		{
			// Nothing is learned, but a hard bot still pays out its bounty.
			DropBounty(bot);
			return;
		}

		float dist = vector.Distance(bot.GetPosition(), killer.GetPosition());
		string weapon = "Melee or other";
		if (source && source != killer)
			weapon = source.GetType();

		m_Brain.BotsKilledByPlayers += 1;
		m_Brain.TotalBotsKilled++;

		if (m_Brain.KillDistanceAvg <= 0)
			m_Brain.KillDistanceAvg = dist;
		else
			m_Brain.KillDistanceAvg = Math.Lerp(m_Brain.KillDistanceAvg, dist, 0.1);
		// The "far" figure jumps up on a long shot and sinks back slowly.
		if (dist > m_Brain.KillDistanceFar)
			m_Brain.KillDistanceFar = Math.Lerp(m_Brain.KillDistanceFar, dist, 0.5);
		else
			m_Brain.KillDistanceFar = Math.Lerp(m_Brain.KillDistanceFar, dist, 0.02);

		float tally;
		m_Brain.Weapons.Find(weapon, tally);
		m_Brain.Weapons.Set(weapon, tally + 1);

		GetZone(bot.GetPosition()).BotsKilled += 1;

		AFHM_PlayerStats ps = GetPlayerStats(killer);
		ps.BotsKilled += 1;
		if (ps.KillDistanceAvg <= 0)
			ps.KillDistanceAvg = dist;
		else
			ps.KillDistanceAvg = Math.Lerp(ps.KillDistanceAvg, dist, 0.15);
		if (bot.AFHM_GetLastHitZone() == "Head")
			ps.HeadshotKills += 1;
		if (dist >= m_Config.LongRangeDistance)
			m_Brain.LongKills += 1;
		else if (dist <= m_Config.CloseRangeDistance)
			m_Brain.CloseKills += 1;
		NoteNight(bot);
		NoteHour();
		DropBounty(bot);
		NoteNewFight(killer);
		m_Dirty = true;

		if (m_Config.DebugLevel >= 1)
			AFHM_Util.Log("seen: " + ps.Name + " killed a bot at " + AFHM_Util.F(dist, 0) + " m with " + weapon + " in zone " + ZoneLabelAt(bot.GetPosition()));
	}

	void RecordPlayerKilled(PlayerBase victim, PlayerBase bot, EntityAI source)
	{
		if (!m_Config.Enabled || m_Config.Frozen)
			return;

		float dist = vector.Distance(bot.GetPosition(), victim.GetPosition());

		m_Brain.PlayersKilledByBots += 1;
		m_Brain.TotalPlayersKilled++;
		GetZone(victim.GetPosition()).PlayersKilled += 1;

		AFHM_PlayerStats ps = GetPlayerStats(victim);
		ps.DeathsToBots += 1;

		NoteNight(bot);
		NoteHour();
		NoteNewFight(victim);
		m_Dirty = true;

		if (m_Config.DebugLevel >= 1)
			AFHM_Util.Log("seen: a bot killed " + ps.Name + " at " + AFHM_Util.F(dist, 0) + " m in zone " + ZoneLabelAt(victim.GetPosition()));
	}

	// Night by the bot's own reckoning: Expansion marks each bot day or night by how much
	// daylight it sees, the same figure it uses to decide when to switch on lights and NVG.
	protected void NoteNight(PlayerBase someBot)
	{
		eAIBase ai = eAIBase.Cast(someBot);
		if (ai && ai.m_eAI_IsDay == 0)
			m_Brain.NightFights += 1;
	}

	float NightShare()
	{
		return m_Brain.NightFights / (m_Brain.BotsKilledByPlayers + m_Brain.PlayersKilledByBots + 2);
	}

	float NightGearShare()
	{
		if (!m_Config.NightCounter || m_Brain.BotsKilledByPlayers + m_Brain.PlayersKilledByBots < m_Config.MinSamples)
			return 0;
		float span = Math.Max(m_Config.NightShareFull - m_Config.NightShareStart, 0.01);
		return Math.Clamp((NightShare() - m_Config.NightShareStart) / span, 0, 1) * m_Config.NightGearShareMax;
	}

	// One extra item where a hard bot died, from the common or the rare list.
	protected void DropBounty(PlayerBase someBot)
	{
		eAIBase ai = eAIBase.Cast(someBot);
		if (!ai || !m_Config.BountyLoot)
			return;
		float from = m_Config.BountyFromDifficulty;
		float strength = Math.Clamp((ai.AFHM_GetDifficulty() - from) / Math.Max(1 - from, 0.01), 0, 1);
		if (strength <= 0 || Math.RandomFloat01() >= strength * m_Config.BountyChanceMax)
			return;

		array<string> list = m_Config.BountyCommon;
		if (m_Config.BountyRare.Count() > 0 && Math.RandomFloat01() < strength * m_Config.BountyRareShareMax)
			list = m_Config.BountyRare;
		if (list.Count() == 0)
			return;
		string item = list.GetRandomElement();
		if (!GetGame().ConfigIsExisting("CfgVehicles " + item) && !GetGame().ConfigIsExisting("CfgMagazines " + item) && !GetGame().ConfigIsExisting("CfgWeapons " + item))
		{
			AFHM_Util.Log("bounty: no item called '" + item + "' (check BountyCommon and BountyRare in config.json)");
			return;
		}
		vector pos = ai.GetPosition() + Vector(Math.RandomFloat(-0.6, 0.6), 0, Math.RandomFloat(-0.6, 0.6));
		pos[1] = GetGame().SurfaceY(pos[0], pos[2]);
		if (!GetGame().CreateObjectEx(item, pos, ECE_PLACE_ON_SURFACE))
			return;
		m_Brain.TotalBountyDrops++;
		if (m_Config.DebugLevel >= 1)
			AFHM_Util.Log("bounty: " + item + " dropped by a bot at difficulty " + AFHM_Util.F(ai.AFHM_GetDifficulty()));
	}

	void RecordHit(PlayerBase victim, PlayerBase attacker, string dmgZone)
	{
		if (!m_Config.Enabled || m_Config.Frozen)
			return;

		if (victim.IsAI())
		{
			m_Brain.HitsOnBots += 1;
			if (dmgZone == "Head")
				m_Brain.HeadHitsOnBots += 1;
		}
		else
		{
			m_Brain.HitsOnPlayers += 1;
			float dist = vector.Distance(victim.GetPosition(), attacker.GetPosition());
			if (m_Brain.BotHitDistanceAvg <= 0)
				m_Brain.BotHitDistanceAvg = dist;
			else
				m_Brain.BotHitDistanceAvg = Math.Lerp(m_Brain.BotHitDistanceAvg, dist, 0.1);
		}
		m_Dirty = true;
	}

	// ------------------------------------------------------------------ what it changes

	// Difficulty for a bot spawning at pos: the global figure, shifted for the zone and the nearest player.
	float DifficultyAt(vector pos, out string why)
	{
		float d = m_Brain.Difficulty;
		why = "global " + AFHM_Util.F(d);

		AFHM_ZoneStats zone;
		if (m_Brain.Zones.Find(ZoneKey(pos), zone) && zone.BotsKilled + zone.PlayersKilled >= m_Config.MinSamples)
		{
			float zoneOffset = Math.Clamp(WinRate(zone.BotsKilled, zone.PlayersKilled) - m_Config.TargetPlayerWinRate, -m_Config.ZoneOffsetMax, m_Config.ZoneOffsetMax);
			if (Math.AbsFloat(zoneOffset) >= 0.01)
			{
				d += zoneOffset;
				why += ", zone " + Signed(zoneOffset);
			}
		}

		PlayerBase nearest = NearestPlayer(pos, m_Config.PlayerInfluenceRadius);
		if (nearest)
		{
			string id = "offline";
			if (nearest.GetIdentity())
				id = nearest.GetIdentity().GetPlainId();
			AFHM_PlayerStats ps;
			if (m_Brain.Players.Find(id, ps) && ps.BotsKilled + ps.DeathsToBots >= m_Config.MinSamples)
			{
				float playerOffset = Math.Clamp(WinRate(ps.BotsKilled, ps.DeathsToBots) - m_Config.TargetPlayerWinRate, -m_Config.PlayerOffsetMax, m_Config.PlayerOffsetMax);
				if (Math.AbsFloat(playerOffset) >= 0.01)
				{
					d += playerOffset;
					why += ", " + ps.Name + " " + Signed(playerOffset);
				}
			}
		}

		return Math.Clamp(d, 0, 1);
	}

	static string Signed(float v)
	{
		if (v >= 0)
			return "+" + AFHM_Util.F(v);
		return AFHM_Util.F(v);
	}

	PlayerBase NearestPlayer(vector pos, float radius)
	{
		m_ScratchPlayers.Clear();
		GetGame().GetPlayers(m_ScratchPlayers);
		PlayerBase best;
		float bestDistSq = radius * radius;
		foreach (Man man: m_ScratchPlayers)
		{
			PlayerBase pb = PlayerBase.Cast(man);
			if (!pb || pb.IsAI() || !pb.IsAlive())
				continue;
			float distSq = vector.DistanceSq(pos, pb.GetPosition());
			if (distSq < bestDistSq)
			{
				bestDistSq = distSq;
				best = pb;
			}
		}
		return best;
	}

	// Hot zones: how strongly players farm bots in a zone, from 0 (not at all, or too few fights
	// to tell) to 1 (players win 15 points or more above the target there).
	float HotZoneStrength(vector pos)
	{
		AFHM_ZoneStats zone;
		if (!m_Brain.Zones.Find(ZoneKey(pos), zone) || zone.BotsKilled + zone.PlayersKilled < m_Config.MinSamples)
			return 0;
		float over = WinRate(zone.BotsKilled, zone.PlayersKilled) - m_Config.TargetPlayerWinRate;
		return Math.Clamp(over / 0.15, 0, 1);
	}

	// Extra bots for a patrol of baseCount spawning at pos.
	int ExtraBotsFor(vector pos, int baseCount)
	{
		if (!m_Config.Enabled || !m_Config.HotZoneExtraBots || baseCount <= 0)
			return 0;
		float strength = HotZoneStrength(pos);
		if (strength <= 0)
			return 0;
		int extra = Math.Round(baseCount * m_Config.HotZoneExtraShareMax * strength);
		if (extra > m_Config.HotZoneExtraBotsMax)
			extra = m_Config.HotZoneExtraBotsMax;
		if (extra < 0)
			extra = 0;
		return extra;
	}

	// Called for every bot a patrol spawns, after Expansion applied the patrol's own settings,
	// and (see eAIBase.AFHM_TuneLate) for bots other mods create without a patrol.
	void TuneBot(eAIBase ai, string patrolName, vector pos, bool allowRoles = false)
	{
		if (!m_Config.Enabled || !ai)
			return;
		ai.AFHM_MarkTuned();

		string why;
		float d = DifficultyAt(pos, why);

		float accScale = ScaleFor(d, m_Config.AccuracyScaleMin, m_Config.AccuracyScaleMax);
		float dmgScale = ScaleFor(d, m_Config.DamageScaleMin, m_Config.DamageScaleMax);
		float recvScale = ScaleFor(d, m_Config.DamageReceivedScaleEasy, m_Config.DamageReceivedScaleHard);

		// A change of under 2% is not worth making: Expansion handles every hit on or by a bot
		// whose damage multiplier is not exactly 1 in a slower, separate way.
		float accMin = ai.m_eAI_AccuracyMin;
		float accMax = ai.m_eAI_AccuracyMax;
		float dmg = ai.m_eAI_DamageMultiplier;
		float recv = ai.m_eAI_DamageReceivedMultiplier;

		if (Math.AbsFloat(accScale - 1) >= 0.02)
		{
			accMin = Math.Clamp(accMin * accScale, 0.05, 1);
			accMax = Math.Clamp(accMax * accScale, accMin, 1);
			ai.eAI_SetAccuracy(accMin, accMax);
		}
		if (Math.AbsFloat(dmgScale - 1) >= 0.02)
		{
			dmg = Math.Max(dmg * dmgScale, 0.05);
			ai.eAI_SetDamageMultiplier(dmg);
		}
		if (Math.AbsFloat(recvScale - 1) >= 0.02)
		{
			recv = Math.Max(recv * recvScale, 0.05);
			ai.eAI_SetDamageReceivedMultiplier(recv);
		}

		// How far a bot notices threats, and how far it goes to check out a gunshot.
		float threat = ai.m_eAI_ThreatDistanceLimit;
		float threatScale = ScaleFor(d, m_Config.ThreatScaleEasy, m_Config.ThreatScaleHard);
		if (Math.AbsFloat(threatScale - 1) >= 0.02)
		{
			threat = Math.Clamp(threat * threatScale, 100, 1100);
			ai.eAI_SetThreatDistanceLimit(threat);
		}
		float hearing = ai.m_eAI_NoiseInvestigationDistanceLimit;
		float hearingScale = ScaleFor(d, m_Config.NoiseScaleEasy, m_Config.NoiseScaleHard);
		if (m_Config.AdaptTactics)
			hearingScale *= HearingScale();
		if (Math.AbsFloat(hearingScale - 1) >= 0.02 && hearing > 0)
		{
			hearing = Math.Max(hearing * hearingScale, 50);
			ai.eAI_SetNoiseInvestigationDistanceLimit(hearing);
		}

		ai.AFHM_SetDifficulty(d);
		m_Brain.TotalBotsTuned++;

		string profile = "difficulty " + AFHM_Util.F(d) + " (" + why + "): accuracy " + AFHM_Util.F(accMin) + "-" + AFHM_Util.F(accMax) + ", damage x" + AFHM_Util.F(dmg) + ", takes x" + AFHM_Util.F(recv) + ", sees " + AFHM_Util.F(threat, 0) + " m, hears " + AFHM_Util.F(hearing, 0) + " m";

		// Range counter: flank wider against snipers, push straight in against rushers, and
		// hand some patrol bots a weapon that answers the way players fight.
		string role;
		if (m_Config.AdaptTactics && StyleStrength() > 0)
		{
			float flankScale = FlankScale();
			if (Math.AbsFloat(flankScale - 1) >= 0.02 && ai.m_eAI_MaxFlankingDistance > 0)
			{
				float flank = ai.m_eAI_MaxFlankingDistance * flankScale;
				ai.eAI_SetMaxFlankingDistance(flank);
				profile += ", flanking " + AFHM_Util.F(flank, 0) + " m";
			}

			string loadout = m_Config.AssaultLoadout;
			role = "assault";
			if (Style() > 0)
			{
				loadout = m_Config.MarksmanLoadout;
				role = "marksman";
			}
			if (allowRoles && loadout && Math.RandomFloat01() < RoleShare())
				ai.AFHM_SwapWeapons(loadout);
			else
				role = "";
		}
		string patrolProfile = profile;
		if (role)
			profile += ", role " + role;

		// Night counter: night-vision goggles for some patrol bots when players fight at night.
		if (allowRoles && Math.RandomFloat01() < NightGearShare())
		{
			ai.AFHM_GiveNightVision(!m_Config.NightGearLootable);
			profile += ", night vision";
		}
		ai.AFHM_SetProfile(profile);

		if (!patrolName)
			patrolName = "unnamed patrol";
		string line = patrolName + " @ " + ZoneLabelAt(pos) + ": " + patrolProfile;
		// One line per patrol in the panel, not one per bot, even when two patrols spawn their
		// bots at the same time and the lines arrive interleaved.
		if (m_Recent.Find(line) == -1)
		{
			m_Recent.Insert(line);
			if (m_Recent.Count() > 6)
				m_Recent.RemoveOrdered(0);
		}

		if (m_Config.DebugLevel >= 2)
			AFHM_Util.Log("tuned: " + patrolName + " bot: " + profile);
	}

	// ------------------------------------------------------------------ what it reports

	protected string TopWeapon(out float share)
	{
		string best;
		float bestCount;
		float total;
		foreach (string name, float count: m_Brain.Weapons)
		{
			total += count;
			if (count > bestCount)
			{
				bestCount = count;
				best = name;
			}
		}
		share = 0;
		if (total > 0)
			share = bestCount / total;
		return best;
	}

	void RefreshInsights()
	{
		float wins;
		float losses;
		int players;
		float counted = CountedFights(wins, losses, players);
		BuildInsights(WinRate(wins, losses), counted, players);
	}

	protected void BuildInsights(float winRate, float counted, int players)
	{
		array<string> ins = m_Brain.Insights;
		ins.Clear();
		float fights = m_Brain.BotsKilledByPlayers + m_Brain.PlayersKilledByBots;

		if (m_Config.Frozen)
			ins.Insert("Learning is FROZEN by an admin: no fights are recorded and nothing fades. Bots are still tuned from what it knows.");
		if (m_Config.PinnedDifficulty >= 0)
			ins.Insert("Difficulty is PINNED at " + AFHM_Util.F(m_Config.PinnedDifficulty) + " by an admin: fights are still learned from, but do not move it.");

		string spread = AFHM_Util.F(counted, 1) + " fights counted from " + players.ToString() + " players";
		if (m_Config.PlayerFightsCap > 0)
			spread += ", at most " + AFHM_Util.F(m_Config.PlayerFightsCap, 0) + " each";
		if (counted < m_Config.DifficultyMinFights)
		{
			ins.Insert("Not enough fights across all players yet (" + spread + "; " + AFHM_Util.F(m_Config.DifficultyMinFights, 0) + " needed): difficulty does not move.");
		}
		else
		{
			string verdict = "about right";
			if (winRate > m_Config.TargetPlayerWinRate + 0.03)
				verdict = "bots are too easy";
			else if (winRate < m_Config.TargetPlayerWinRate - 0.03)
				verdict = "bots are too hard";
			ins.Insert("Players win " + AFHM_Util.Pct(winRate) + " of lethal fights (" + spread + "; target " + AFHM_Util.Pct(m_Config.TargetPlayerWinRate) + "): " + verdict + ".");
		}

		float d = m_Brain.Difficulty;
		ins.Insert("Difficulty " + AFHM_Util.F(d) + ": accuracy x" + AFHM_Util.F(ScaleFor(d, m_Config.AccuracyScaleMin, m_Config.AccuracyScaleMax)) + ", damage x" + AFHM_Util.F(ScaleFor(d, m_Config.DamageScaleMin, m_Config.DamageScaleMax)) + ", damage taken x" + AFHM_Util.F(ScaleFor(d, m_Config.DamageReceivedScaleEasy, m_Config.DamageReceivedScaleHard)) + ".");

		if (m_Brain.KillDistanceAvg > 0)
		{
			ins.Insert("Players kill from " + AFHM_Util.F(m_Brain.KillDistanceAvg, 0) + " m on average, long shots around " + AFHM_Util.F(m_Brain.KillDistanceFar, 0) + " m. Bots see x" + AFHM_Util.F(ScaleFor(d, m_Config.ThreatScaleEasy, m_Config.ThreatScaleHard)) + " as far and hear x" + AFHM_Util.F(ScaleFor(d, m_Config.NoiseScaleEasy, m_Config.NoiseScaleHard) * HearingScale()) + " as far as configured.");
			if (m_Config.NightCounter && fights >= m_Config.MinSamples)
			{
				string night = AFHM_Util.Pct(NightShare()) + " of fights happen at night: ";
				if (NightGearShare() > 0)
					night += "up to " + AFHM_Util.Pct(NightGearShare()) + " of new patrol bots get night vision.";
				else
					night += "below " + AFHM_Util.Pct(m_Config.NightShareStart) + ", so no night vision is handed out.";
				ins.Insert(night);
			}
			if (m_Config.BountyLoot && m_Brain.TotalBountyDrops > 0)
				ins.Insert("Bounty loot dropped by hard bots so far: " + m_Brain.TotalBountyDrops.ToString() + " items.");
		}

		if (m_Brain.BotsKilledByPlayers >= m_Config.MinSamples)
		{
			float kills = m_Brain.BotsKilledByPlayers;
			string range = "Players kill " + AFHM_Util.Pct(m_Brain.LongKills / kills) + " of bots beyond " + AFHM_Util.F(m_Config.LongRangeDistance, 0) + " m and " + AFHM_Util.Pct(m_Brain.CloseKills / kills) + " within " + AFHM_Util.F(m_Config.CloseRangeDistance, 0) + " m: ";
			if (!m_Config.AdaptTactics || StyleStrength() <= 0)
				range += "no clear style, tactics unchanged.";
			else if (Style() > 0)
				range += "snipers. Bots flank x" + AFHM_Util.F(FlankScale()) + " as wide and up to " + AFHM_Util.Pct(RoleShare()) + " carry marksman rifles.";
			else
				range += "rushers. Bots flank x" + AFHM_Util.F(FlankScale()) + " as wide and up to " + AFHM_Util.Pct(RoleShare()) + " carry automatics.";
			ins.Insert(range);
		}

		if (m_Brain.HitsOnBots >= 5)
			ins.Insert("Headshots are " + AFHM_Util.Pct(m_Brain.HeadHitsOnBots / m_Brain.HitsOnBots) + " of the hits players land on bots.");

		float share;
		string weapon = TopWeapon(share);
		if (weapon)
			ins.Insert("Favourite weapon against bots: " + weapon + " (" + AFHM_Util.Pct(share) + " of kills).");

		string hotKey;
		float hotCount;
		foreach (string zKey, AFHM_ZoneStats zone: m_Brain.Zones)
		{
			if (zone.BotsKilled > hotCount)
			{
				hotCount = zone.BotsKilled;
				hotKey = zKey;
			}
		}
		if (hotKey && hotCount >= m_Config.MinSamples)
		{
			AFHM_ZoneStats hot = m_Brain.Zones.Get(hotKey);
			float hotOffset = Math.Clamp(WinRate(hot.BotsKilled, hot.PlayersKilled) - m_Config.TargetPlayerWinRate, -m_Config.ZoneOffsetMax, m_Config.ZoneOffsetMax);
			string hotLine = "Bots die most around " + AFHM_Announcer.PlaceName(ZoneCentre(hotKey)) + " (" + AFHM_Util.F(hot.BotsKilled, 1) + " lost, " + AFHM_Util.F(hot.PlayersKilled, 1) + " players killed): local difficulty " + Signed(hotOffset);
			float hotStrength = HotZoneStrength(ZoneCentre(hotKey));
			if (m_Config.HotZoneExtraBots && hotStrength > 0)
				hotLine += ", patrols there up to " + AFHM_Util.Pct(m_Config.HotZoneExtraShareMax * hotStrength) + " bigger (at most +" + m_Config.HotZoneExtraBotsMax.ToString() + " bots)";
			ins.Insert(hotLine + ".");
		}

		int peakHour = -1;
		float peak;
		for (int h = 0; h < m_Brain.HourActivity.Count(); h++)
		{
			if (m_Brain.HourActivity[h] > peak)
			{
				peak = m_Brain.HourActivity[h];
				peakHour = h;
			}
		}
		if (peakHour >= 0)
			ins.Insert("Most fighting happens around " + peakHour.ToStringLen(2) + ":00 in-game time.");
	}

	// The debug text: for report.txt (withPlayers) and for the in-game panel.
	array<string> BuildReport(bool withPlayers)
	{
		array<string> r = new array<string>;
		r.Insert("AF HIVEMIND " + AFHM_Const.VERSION + " - generation " + m_Brain.Generation.ToString() + " - " + AFHM_Util.Now());
		string state = "ON";
		if (!m_Config.Enabled)
			state = "OFF (Enabled is false in config.json)";
		if (m_Config.Frozen)
			state += " | learning FROZEN";
		string pinned = "";
		if (m_Config.PinnedDifficulty >= 0)
			pinned = " PINNED";
		r.Insert("Tuning " + state + " | threat level " + AFHM_Announcer.Level(m_Brain.Difficulty).ToString() + "/10 (difficulty " + AFHM_Util.F(m_Brain.Difficulty) + pinned + "; 5 = as configured)");
		r.Insert("Remembered: " + AFHM_Util.F(m_Brain.BotsKilledByPlayers, 1) + " bots lost, " + AFHM_Util.F(m_Brain.PlayersKilledByBots, 1) + " players killed | lifetime " + m_Brain.TotalBotsKilled.ToString() + " / " + m_Brain.TotalPlayersKilled.ToString() + " | bots tuned " + m_Brain.TotalBotsTuned.ToString());
		r.Insert("New fights since the last evolve step: " + AFHM_Util.F(m_NewEvidence, 0) + " | next step in " + AFHM_Util.F(Math.Max(m_Config.EvolveIntervalSeconds - (GetGame().GetTickTime() - m_LastEvolve), 0), 0) + " s");
		r.Insert(" ");
		r.Insert("WHAT IT LEARNED");
		if (m_Brain.Insights.Count() == 0)
			r.Insert("  nothing yet: the first evolve step has not run");
		foreach (string insight: m_Brain.Insights)
			r.Insert("  " + insight);
		r.Insert(" ");
		r.Insert("LATEST PATROLS IT TUNED");
		if (m_Recent.Count() == 0)
			r.Insert("  none since the server started");
		foreach (string recent: m_Recent)
			r.Insert("  " + recent);

		if (withPlayers)
		{
			r.Insert(" ");
			r.Insert("PLAYERS (bots killed / deaths to bots / average kill distance)");
			if (m_Brain.Players.Count() == 0)
				r.Insert("  none yet");
			foreach (string id, AFHM_PlayerStats ps: m_Brain.Players)
				r.Insert("  " + ps.Name + " [" + id + "]: " + AFHM_Util.F(ps.BotsKilled, 1) + " / " + AFHM_Util.F(ps.DeathsToBots, 1) + " / " + AFHM_Util.F(ps.KillDistanceAvg, 0) + " m");
		}
		return r;
	}

	bool IsAdmin(PlayerIdentity identity)
	{
		if (!GetGame().IsMultiplayer())
			return true;
		if (!identity)
			return false;
		return m_Config.Admins.Find(identity.GetPlainId()) > -1;
	}

	// ------------------------------------------------------------------ panel RPC limits

	// "Name [id]" for the log; the name is the player's own, so it is cleaned.
	string WhoIs(PlayerIdentity who)
	{
		if (!who)
			return "offline admin";
		return AFHM_Util.Clean(who.GetName(), 32) + " [" + who.GetPlainId() + "]";
	}

	// True when this much time has passed since the player's last stamp in the table (and
	// stamps it now); false when the call came too soon and is to be ignored.
	protected bool StampOk(map<string, float> table, PlayerIdentity who, float gap)
	{
		string id = "offline";
		if (who)
			id = who.GetPlainId();
		float now = GetGame().GetTickTime();
		float last;
		if (table.Find(id, last) && now - last < gap)
			return false;
		table.Set(id, now);
		return true;
	}

	// Panel requests (command false) and admin buttons (command true), per player.
	bool RpcAllowed(PlayerIdentity who, bool command)
	{
		if (command)
			return StampOk(m_RpcLastCommand, who, RPC_COMMAND_GAP);
		return StampOk(m_RpcLastRequest, who, RPC_REQUEST_GAP);
	}

	// Refusals are logged now and then, not once per spammed message.
	bool RefusalLogAllowed(PlayerIdentity who)
	{
		return StampOk(m_RpcLastRefusal, who, RPC_REFUSAL_LOG_GAP);
	}

	// Players who left would otherwise stay in the tables for ever.
	protected void PruneRpcStamps(map<string, float> table, float now)
	{
		if (table.Count() < 32)
			return;
		array<string> old = new array<string>;
		foreach (string id, float stamp: table)
		{
			if (now - stamp > 120)
				old.Insert(id);
		}
		foreach (string gone: old)
			table.Remove(gone);
	}

	// ------------------------------------------------------------------ admin controls

	// A button on the in-game controls panel. The caller has checked the sender is an admin.
	void AdminCommand(PlayerIdentity who, string cmd)
	{
		string name = WhoIs(who);
		float current = m_Brain.Difficulty;
		if (m_Config.PinnedDifficulty >= 0)
			current = m_Config.PinnedDifficulty;

		string done;
		if (cmd == "freeze")
		{
			m_Config.Frozen = true;
			done = "froze learning";
		}
		else if (cmd == "resume")
		{
			if (m_Config.Frozen)
				m_Brain.LastFadeTimestamp = ExpansionStatic.GetTimestamp(true);
			m_Config.Frozen = false;
			done = "resumed learning";
		}
		else if (cmd == "pin")
		{
			done = "pinned difficulty at " + AFHM_Util.F(PinAt(current));
		}
		else if (cmd == "pin_down")
		{
			done = "pinned difficulty at " + AFHM_Util.F(PinAt(LevelStep(current, -1)));
		}
		else if (cmd == "pin_up")
		{
			done = "pinned difficulty at " + AFHM_Util.F(PinAt(LevelStep(current, 1)));
		}
		else if (cmd == "unpin")
		{
			m_Config.PinnedDifficulty = -1;
			done = "unpinned difficulty: it learns again from " + AFHM_Util.F(m_Brain.Difficulty);
		}
		else if (cmd == "evolve")
		{
			Evolve();
			done = "ran an evolve step: difficulty " + AFHM_Util.F(m_Brain.Difficulty);
		}
		else if (cmd == "reset")
		{
			ResetBrain();
			done = "reset the brain (the old one is in AFHiveMind\\backups)";
		}
		else if (cmd == "reload")
		{
			if (LoadConfig())
				done = "reloaded config.json";
			else
				done = "tried to reload config.json, but it has an error (see hivemind.log); the settings in use are kept";
		}
		else if (cmd.IndexOf("zreset:") == 0)
		{
			// Forget one area: its bots go back to the map's level, and players near it are told.
			string zoneKey = cmd.Substring(7, cmd.Length() - 7);
			if (!m_Brain.Zones.Contains(zoneKey))
				return;
			string zonePlace = AFHM_Announcer.PlaceName(ZoneCentre(zoneKey));
			m_Brain.Zones.Remove(zoneKey);
			done = "reset the area around " + zonePlace + " (zone " + ZoneLabel(zoneKey) + ")";
		}
		else
		{
			return;
		}

		AFHM_Util.Log("admin " + name + ": " + done);
		AFHM_Discord.AdminAction(this, name, done);
		// Reload only reads the file; every other button stores Frozen and PinnedDifficulty.
		if (cmd != "reload")
			SaveConfig();
		RefreshInsights();
		Save();
		AnnounceSoon();
	}

	// Admin clicks are announced after a short wait, so several clicks in a row give one
	// notification for where they ended (and none if they ended where they started).
	protected void AnnounceSoon()
	{
		GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).Remove(AnnounceNow);
		GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(AnnounceNow, AFHM_Const.ADMIN_ANNOUNCE_DELAY_MS, false);
	}

	// Posts the F10 clicks collected for Discord (see AFHM_Discord.AdminAction).
	void FlushDiscordAdmin()
	{
		AFHM_Discord.FlushAdminActions();
	}

	void AnnounceNow()
	{
		AFHM_Announcer.Check(this);
		Save();
	}

	// The middle of the threat level one above (+1) or below (-1) the given difficulty, so
	// every Easier/Harder click moves the level by exactly one (1-10).
	protected float LevelStep(float difficulty, int dir)
	{
		int level = Math.Clamp(AFHM_Announcer.Level(difficulty) + dir, 1, 10);
		float target = level;
		return target / 10;
	}

	protected float PinAt(float value)
	{
		float pin = Math.Clamp(Math.Round(value * 100) / 100, 0, 1);
		m_Config.PinnedDifficulty = pin;
		m_Brain.Difficulty = pin;
		return pin;
	}

	// Starts over with an empty brain. The current one is saved first and kept in the backups
	// folder as reset_brain_<date>_<time>.json, outside the daily backups that get cleaned up.
	protected void ResetBrain()
	{
		Save();
		if (!FileExist(AFHM_Const.BACKUP_DIR))
			MakeDirectory(AFHM_Const.BACKUP_DIR);
		string stamp = AFHM_Util.Now();
		stamp.Replace(":", "-");
		stamp.Replace(" ", "_");
		if (FileExist(AFHM_Const.BRAIN_PATH))
			CopyFile(AFHM_Const.BRAIN_PATH, AFHM_Const.BACKUP_DIR + "/reset_brain_" + stamp + ".json");

		AFHM_Brain fresh = new AFHM_Brain();
		fresh.Validate();
		// Keep what players were last told, so they hear that the bots went back to normal.
		fresh.AnnouncedDifficulty = m_Brain.AnnouncedDifficulty;
		fresh.AnnounceFormat = m_Brain.AnnounceFormat;
		array<string> told = m_Brain.AnnouncedAreas.GetKeyArray();
		foreach (string toldKey: told)
			fresh.AnnouncedAreas.Set(toldKey, m_Brain.AnnouncedAreas.Get(toldKey));
		fresh.LastFadeTimestamp = ExpansionStatic.GetTimestamp(true);
		if (m_Config.PinnedDifficulty >= 0)
			fresh.Difficulty = Math.Clamp(m_Config.PinnedDifficulty, 0, 1);
		m_Brain = fresh;
		m_NewEvidence = 0;
		m_NewByPlayer.Clear();
	}

	// The text sent to an admin's debug panel.
	array<string> PanelLines()
	{
		// The panel is 640 px wide: longer lines continue, indented, on the next row.
		array<string> source = BuildReport(false);
		source.Insert(" ");
		source.Insert("Admin controls (freeze, pin, reset): F10, rebindable under Controls > AF HiveMind.");
		array<string> lines = new array<string>;
		foreach (string full: source)
		{
			string rest = full;
			while (rest.Length() > PANEL_COLUMNS)
			{
				int cut = PANEL_COLUMNS;
				while (cut > 20 && rest.Get(cut) != " ")
					cut--;
				// No space to break at: cut between letters, never inside one.
				if (rest.Get(cut) != " ")
				{
					cut = AFHM_Util.Cut(rest, PANEL_COLUMNS).Length();
					lines.Insert(rest.Substring(0, cut));
					rest = "      " + rest.Substring(cut, rest.Length() - cut);
					continue;
				}
				lines.Insert(rest.Substring(0, cut));
				rest = "      " + rest.Substring(cut + 1, rest.Length() - cut - 1);
			}
			lines.Insert(rest);
		}
		return lines;
	}

	// ------------------------------------------------------------------ panel items

	// The report for the F9 panel and the F10 admin controls, as labelled items the client lays
	// out in sections ("tag|text|text"):
	//   H  title             V  version            L  threat level (1-10)
	//   C  status chip|tone  K  key|value          T  section title
	//   I  item text         P  patrol|place|details
	// Each item is short: DayZ drops RPCs that carry long strings.
	array<string> PanelItems()
	{
		array<string> r = new array<string>;
		r.Insert("H|AF HiveMind");
		r.Insert("V|" + AFHM_Const.VERSION);
		r.Insert("L|" + AFHM_Announcer.Level(m_Brain.Difficulty).ToString());

		if (!m_Config.Enabled)
			r.Insert("C|Switched off|bad");
		else if (m_Config.Frozen)
			r.Insert("C|Learning frozen|warn");
		else
			r.Insert("C|Learning|good");
		if (m_Config.PinnedDifficulty >= 0)
			r.Insert("C|Pinned at " + AFHM_Util.F(m_Config.PinnedDifficulty) + "|warn");
		if (m_Config.Notify)
			r.Insert("C|Notifications on|info");

		float wins;
		float losses;
		int players;
		float counted = CountedFights(wins, losses, players);
		r.Insert("K|Difficulty|" + AFHM_Util.F(m_Brain.Difficulty) + "  (0.5 = as configured)");
		r.Insert("K|Players win|" + AFHM_Util.Pct(WinRate(wins, losses)) + " of fights  (target " + AFHM_Util.Pct(m_Config.TargetPlayerWinRate) + ")");
		r.Insert("K|Fights counted|" + AFHM_Util.F(counted, 1) + " from " + players.ToString() + " players  (moves from " + AFHM_Util.F(m_Config.DifficultyMinFights, 0) + ")");
		r.Insert("K|Remembered|" + AFHM_Util.F(m_Brain.BotsKilledByPlayers, 1) + " bots lost, " + AFHM_Util.F(m_Brain.PlayersKilledByBots, 1) + " players killed");
		r.Insert("K|Lifetime|" + m_Brain.TotalBotsKilled.ToString() + " bots lost, " + m_Brain.TotalPlayersKilled.ToString() + " players killed, " + m_Brain.TotalBotsTuned.ToString() + " bots tuned");
		r.Insert("K|Next step|in " + AFHM_Util.F(Math.Max(m_Config.EvolveIntervalSeconds - (GetGame().GetTickTime() - m_LastEvolve), 0), 0) + " s  (generation " + m_Brain.Generation.ToString() + ", " + AFHM_Util.F(m_NewEvidence, 0) + " new fights)");

		// What it learned, sorted into topics.
		array<string> topics = {"Difficulty", "How players fight", "Hot zones", "Time of day", "Loot"};
		map<string, ref array<string>> byTopic = new map<string, ref array<string>>;
		foreach (string topicName: topics)
			byTopic.Insert(topicName, new array<string>);
		foreach (string insight: m_Brain.Insights)
			byTopic.Get(TopicOf(insight)).Insert(insight);
		if (m_Brain.Insights.Count() == 0)
		{
			r.Insert("T|What it learned");
			r.Insert("I|Nothing yet: the first learning step has not run.");
		}
		foreach (string topic: topics)
		{
			array<string> said = byTopic.Get(topic);
			if (said.Count() == 0)
				continue;
			r.Insert("T|" + topic);
			foreach (string line: said)
				r.Insert("I|" + Shorten(line, 280));
		}

		r.Insert("T|Latest patrols");
		if (m_Recent.Count() == 0)
			r.Insert("I|None since the server started.");
		for (int i = m_Recent.Count() - 1; i >= 0; i--)
		{
			// "Alpha @ 4750 / 10250: difficulty ..." -> patrol, nearest town, details.
			string recent = m_Recent[i];
			int at = recent.IndexOf(" @ ");
			int colon = recent.IndexOf(": ");
			if (at < 0 || colon < at)
			{
				r.Insert("I|" + Shorten(recent, 280));
				continue;
			}
			string patrol = recent.Substring(0, at);
			string coords = recent.Substring(at + 3, colon - at - 3);
			string details = recent.Substring(colon + 2, recent.Length() - colon - 2);
			r.Insert("P|" + Shorten(patrol, 32) + "|" + Shorten(PlaceOfCoords(coords), 40) + "|" + Shorten(details, 215));
		}
		PanelZones(r);
		return r;
	}

	// "Z|key|place|level|gap" for each area above or below the map, biggest gap first, for the
	// hot-zone list (with a reset button each) in the admin controls.
	protected void PanelZones(array<string> r)
	{
		array<string> zoneKeys = m_Brain.Zones.GetKeyArray();
		array<string> picked = new array<string>;
		array<int> gaps = new array<int>;
		foreach (string zk: zoneKeys)
		{
			int g = AFHM_Announcer.AreaGap(this, zk);
			if (g != 0)
			{
				picked.Insert(zk);
				gaps.Insert(g);
			}
		}
		int mapLevel = AFHM_Announcer.Level(m_Brain.Difficulty);
		for (int n = 0; n < 6 && picked.Count() > 0; n++)
		{
			int best = 0;
			for (int j = 1; j < picked.Count(); j++)
			{
				if (Math.AbsInt(gaps[j]) > Math.AbsInt(gaps[best]))
					best = j;
			}
			string key = picked[best];
			int level = AFHM_Announcer.Level(Math.Clamp(m_Brain.Difficulty + AFHM_Announcer.AreaOffset(this, key), 0, 1));
			r.Insert("Z|" + key + "|" + Shorten(AFHM_Announcer.PlaceName(ZoneCentre(key)), 24) + "|" + level.ToString() + "|" + gaps[best].ToString() + "|" + mapLevel.ToString());
			picked.Remove(best);
			gaps.Remove(best);
		}
	}

	protected static string TopicOf(string insight)
	{
		string low = insight;
		low.ToLower();
		if (low.Contains("bounty"))
			return "Loot";
		if (low.Contains("night") || low.Contains(":00"))
			return "Time of day";
		if (low.Contains("die most") || low.Contains("zone"))
			return "Hot zones";
		if (low.Contains("kill from") || low.Contains("weapon") || low.Contains("headshot") || low.Contains("beyond") || low.Contains("snipe") || low.Contains("rush"))
			return "How players fight";
		return "Difficulty";
	}

	protected static string Shorten(string text, int most)
	{
		return AFHM_Util.Shorten(text, most);
	}

	// "4750 / 10250" -> the nearest town's name.
	protected static string PlaceOfCoords(string coords)
	{
		array<string> parts = new array<string>;
		coords.Split("/", parts);
		if (parts.Count() != 2)
			return coords;
		string east = parts[0];
		string north = parts[1];
		east.Trim();
		north.Trim();
		return AFHM_Announcer.PlaceName(Vector(east.ToFloat(), 0, north.ToFloat()));
	}
};
