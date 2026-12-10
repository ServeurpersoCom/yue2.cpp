// mirrors Yue2Request from request.h
// all fields optional except style: unset = server applies default

// one sampling preset per autoregressive stage
export interface Yue2Sampling {
	temperature?: number;
	top_p?: number;
	top_k?: number;
	repetition_penalty?: number;
	penalty_window?: number;
	min_tokens?: number;
	max_tokens?: number;
}

export interface Yue2Request {
	style: string;
	lyrics?: string;
	abc?: string;
	cot?: string;
	duration?: number;
	lm_seed?: number;
	seed?: number;
	steps?: number;
	lm_batch_size?: number;
	synth_batch_size?: number;
	cfg_scale?: number;
	semantic_tokens?: string;
	abc_sampling: Yue2Sampling;
	semantic_sampling: Yue2Sampling;
	output_format?: string;
	peak_clip?: number;
	mp3_bitrate?: number;
	mastering_profile?: string;
	// lyric-fit estimate in seconds: auto duration stops near 1.2x it + 15 s
	duration_estimate?: number;
	// score re-draws when the score has no sung melody or misses choruses
	score_retries?: number;
	follow_lyrics?: boolean;
	// copy the first chorus melody into later choruses (server default on)
	chorus_lock?: boolean;
	// vocal clarity chain: off, mix (EQ, de-ess, compression) or stems
	vocal_polish?: string;
	generation_warning?: string;
}

// GET /props response
export interface Yue2Props {
	version: string;
	model: string;
	vae: string;
	sample_rate: number;
	frame_rate: number;
	context: number;
	defaults: Yue2Request;
}

// what we store in IndexedDB per song
export interface Song {
	ensemble?: {profiles:string[];order:number[];sectionSeconds:number};
	libraryKey?: string;
	mediaRevision?: number;
	videoRevision?: number;
	videoVersion?: string;
	videoOutdated?: boolean;
	artworkJobId?: string;
	videoJobId?: string;
	youtubeDraft?: import('./youtube.js').YouTubeDraft;
	takeGroup?: string;
	sourceJob?: string;
	sourceIndex?: number;
	id?: number;
	name: string;
	format: string;
	created: number;
	style: string;
	// style profiles blended for this song (ids into music_styles/ plus their
	// weights), snapshotted at generation so the card can name them. Absent
	// on older records, imports and remixes, which fall back to the style prompt.
	musicStyles?: { id: string; weight: number }[];
	// lyric engines blended for this song (ids into lyric_styles/ plus their
	// weights), snapshotted alongside the music blend. Same fallback rules.
	lyricStyles?: { id: string; weight: number }[];
	seed: number; // the LM seed, the one that decides which song it is
	// length of the audio in seconds, decoded once and cached with the peaks
	duration: number;
	// the score the model wrote, editable and resubmittable as abc
	score: string;
	request: Yue2Request;
	audio: Blob;
	originalAudio?: Blob;
	// Mix before the last vocal-balance operation, retained for A/B playback.
	vocalOriginalAudio?: Blob;
	// Optional decoded-audio artwork. Stored as a Blob, never a temporary URL.
	artwork?: Blob;
	albumId?: string;
	albumTitle?: string;
	albumTrackId?: string;
	trackNumber?: number;
	video?: Blob;
	// user-marked favorite, persisted across reloads. Acts as a sticky
	// flag for the bulk "Delete non-favorites" action.
	favorite?: boolean;
	// 4096 normalized peaks [0..1] cached after the first decode, so F5
	// and re-mounts skip decodeAudioData entirely. Downsampled at draw
	// time to whatever canvas width is on screen.
	peaks?: Float32Array;
}
