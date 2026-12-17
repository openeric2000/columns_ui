// ESLyric 來源腳本：向 foo_local_lyrics.dll 的本機小服務查本機歌詞。
// 安裝：複製到 profile\eslyric-data\scripts\searcher\，在 ESLyric 的歌詞來源清單排第一，
// 並取消勾選內建的「本機檔案」（Tools → ESLyric → 歌詞選項 → 歌詞來源）。
// 協定見 foo_local_lyrics\adapter\eslyric_bridge.cpp。

const ENDPOINT = 'http://127.0.0.1:47361/lyrics';
const SOURCE_NAME = '本機歌詞（快速）';
// 元件沒開時，連 127.0.0.1 要約 2 秒才回錯誤（2026-12-12 Step 1 實測，timeout 管不到連線階段），
// 所以失敗一次就記下時間，1 分鐘內直接跳過，過了再試（元件晚載入或重開後能自己接回來）
const SKIP_AFTER_FAIL_MS = 60 * 1000;

export function getConfig(cfg) {
	cfg.name = SOURCE_NAME;
	cfg.version = '0.1';
	cfg.author = 'Nocturne';
	// false：meta.title／artist 是 ESLyric 照「搜尋設定」整理過的搜尋欄位，rawTitle 這些是原始標籤（wiki）。
	// 兩份都送：原始的給範本後備用，整理過的讓元件跟內建本機來源一樣多比「演出者 - 標題」「標題」。
	cfg.useRawMeta = false;
}

export function getLyrics(meta, man) {
	const failedAt = parseInt(man.getSvcData('failedAt') || '0', 10);
	if (failedAt && Date.now() - failedAt < SKIP_AFTER_FAIL_MS) return;

	const enc = (value) => encodeURIComponent(value || '');
	const title = meta.rawTitle || meta.title;
	const artist = meta.rawArtist || meta.artist;
	const album = meta.rawAlbum || meta.album;
	const body = 'path=' + enc(meta.rawPath)
		+ '&subsong=' + (meta.subSong || 0)
		+ '&title=' + enc(title)
		+ '&artist=' + enc(artist)
		+ '&album=' + enc(album)
		+ '&stitle=' + enc(meta.title)
		+ '&sartist=' + enc(meta.artist);

	const settings = {
		url: ENDPOINT,
		method: 'post',
		body,
		headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
		timeout: 3000,
	};

	request(settings, (err, res, text) => {
		if (err || !res || res.statusCode !== 200) {
			man.setSvcData('failedAt', String(Date.now()));
			return;
		}
		man.setSvcData('failedAt', '0');

		let json;
		try {
			json = JSON.parse(text);
		} catch (e) {
			return;
		}

		for (const item of json.results || []) {
			const lyric = man.createLyric();
			lyric.title = title;
			lyric.artist = artist;
			lyric.album = album;
			lyric.lyricText = item.text;
			lyric.location = item.path;
			lyric.source = SOURCE_NAME;
			lyric.isLocal = true; // 不帶的話 ESLyric 播滿約一分鐘會在儲存位置再存一份（Step 1 實測）
			lyric.confidence = 100; // 低於使用者設的最小匹配度就不會自動載入；照範本找到的就是要用的
			man.addLyric(lyric);
		}
	});
}
