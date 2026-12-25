const interruptionText =
	/internal error; reference|reset because its code was updated|script has been upgraded|Lane socket closed/i;

/** Interruptions one run may repeat; a full managed run plus these stays within its 640 lane calls. */
export const MAXIMUM_INTERRUPTIONS = 4;

/** The pause after an interruption that follows `earlier` others, or undefined when none are left. */
export function retryDelay(earlier: number, firstMs = 5000): number | undefined {
	return earlier < MAXIMUM_INTERRUPTIONS ? firstMs * 2 ** earlier : undefined;
}

/** Whether a failure is the platform replacing a Durable Object under a call. */
export function interrupted(text: string): boolean {
	return interruptionText.test(text);
}

const unservedText = /<title>Script not found|^error code: 1042/;

/**
 * Sends a request again while the edge answers that the script does not exist, up to 20 times.
 * Such an answer never reached the Worker, so the repeat cannot run anything twice.
 */
export async function served(request: () => Promise<Response>, waitMs = 3000) {
	for (let attempt = 1; ; attempt++) {
		const response = await request();
		const body = await response.text();
		if (response.ok || !unservedText.test(body) || attempt === 20) return { response, body };
		await new Promise((resolve) => setTimeout(resolve, waitMs));
	}
}
