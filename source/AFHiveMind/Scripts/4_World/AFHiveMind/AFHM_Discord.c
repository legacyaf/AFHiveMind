// Posts to a Discord channel through a webhook (config.json: DiscordWebhookUrl): threat level
// changes and admin actions, so staff can follow what the HiveMind and the admins do.
// Server side only. The URL is a secret: it is never sent to players and never logged.

class AFHM_DiscordCallback extends RestCallback
{
	override void OnError(int errorCode)
	{
		AFHM_Util.Log("discord: the post failed (error " + errorCode.ToString() + "); check DiscordWebhookUrl");
	}

	override void OnTimeout()
	{
		AFHM_Util.Log("discord: the post timed out");
	}

	override void OnSuccess(string data, int dataSize)
	{
		AFHM_Discord.s_Delivered++;
	}
};

class AFHM_Discord
{
	protected static ref AFHM_DiscordCallback s_Callback;
	protected static bool s_WarnedUrl;
	// F10 clicks waiting to be posted together.
	protected static ref array<string> s_AdminLines;
	protected static AFHiveMind s_AdminHm;
	protected static const int ADMIN_BATCH_MS = 5000;
	protected static const int ADMIN_LINES_MAX = 15;
	// Counted for the test mission.
	static int s_Posted;
	static int s_Delivered;
	static int s_AdminPosts;

	// A threat level announcement: the title in bold, then the text.
	static void Announcement(AFHiveMind hm, string title, string text, bool area)
	{
		if (!hm || !hm.m_Config)
			return;
		if (area && !hm.m_Config.DiscordAreaChanges)
			return;
		if (!area && !hm.m_Config.DiscordMapChanges)
			return;
		AFHM_Discord.Post(hm, "**" + title + "**\n" + text);
	}

	// An F10 button press: who and what. Clicks within a few seconds of the first one are posted
	// together as one message, so a burst of clicks stays well under Discord's webhook rate limit.
	static void AdminAction(AFHiveMind hm, string who, string done)
	{
		if (!hm || !hm.m_Config || !hm.m_Config.DiscordAdminActions)
			return;
		if (!s_AdminLines)
			s_AdminLines = new array<string>;
		s_AdminLines.Insert("**Admin** " + who + ": " + done);
		s_AdminHm = hm;
		// A full batch goes at once; otherwise the first click of a batch starts the wait.
		if (s_AdminLines.Count() >= ADMIN_LINES_MAX)
		{
			GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).Remove(hm.FlushDiscordAdmin);
			AFHM_Discord.FlushAdminActions();
		}
		else if (s_AdminLines.Count() == 1)
		{
			GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(hm.FlushDiscordAdmin, ADMIN_BATCH_MS, false);
		}
	}

	static void FlushAdminActions()
	{
		if (!s_AdminLines || s_AdminLines.Count() == 0 || !s_AdminHm)
			return;
		string text = "";
		foreach (string line: s_AdminLines)
		{
			if (text != "")
				text += "\n";
			text += line;
		}
		s_AdminLines.Clear();
		s_AdminPosts++;
		AFHM_Discord.Post(s_AdminHm, text);
	}

	static void Post(AFHiveMind hm, string content)
	{
		string url = hm.m_Config.DiscordWebhookUrl;
		url = url.Trim();
		if (url == "")
			return;
		// https only (a local address is allowed for testing), so the secret URL is never sent in the clear.
		if (url.IndexOf("https://") != 0 && url.IndexOf("http://127.0.0.1") != 0 && url.IndexOf("http://localhost") != 0)
		{
			if (!s_WarnedUrl)
				AFHM_Util.Log("discord: DiscordWebhookUrl must start with https:// ; nothing posted");
			s_WarnedUrl = true;
			return;
		}
		RestApi api = GetRestApi();
		if (!api)
			api = CreateRestApi();
		if (!api)
			return;
		// Discord answers a webhook post with an empty "204", which the game's web client reports
		// as an error; with wait=true it answers "200" and the message, so a success is a success.
		if (url.IndexOf("discord.com/api/webhooks/") > 0 && url.IndexOf("?") < 0)
			url += "?wait=true";
		RestContext ctx = api.GetRestContext(url);
		if (!ctx)
			return;
		ctx.SetHeader("application/json");
		if (!s_Callback)
			s_Callback = new AFHM_DiscordCallback();

		string message = content;
		message = AFHM_Util.Shorten(message, 1900);
		// allowed_mentions empty: a player name like "@everyone" can never ping the channel.
		string body = "{\"username\":\"" + AFHM_Discord.Escape(hm.m_Config.DiscordName) + "\",\"content\":\"" + AFHM_Discord.Escape(message) + "\",\"allowed_mentions\":{\"parse\":[]}}";
		ctx.POST(s_Callback, "", body);
		s_Posted++;
	}

	// Text made safe inside a JSON string. Line breaks become \n; every other control
	// character becomes a space (left raw, it makes the JSON invalid and Discord refuses it).
	static string Escape(string text)
	{
		string t = text;
		t.Replace("\\", "\\\\");
		t.Replace("\"", "\\\"");
		t.Replace("\r", "");
		t.Replace("\n", "\\n");
		return AFHM_Util.NoControlChars(t);
	}
};
