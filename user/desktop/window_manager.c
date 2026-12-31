#include "window_manager.h"

static uint64_t rect_pixels(const struct pros_desktop_rect *bounds)
{
    return (uint64_t)bounds->width * (uint64_t)bounds->height;
}

static int find(const struct pros_wm *wm, uint64_t id)
{
    if (id == 0u) return -1;
    for (uint32_t i = 0; i < wm->count; ++i)
        if (wm->slot[wm->order[i]].id == id) return (int)i;
    return -1;
}

/* Validate public state before using indexes, lengths, or surface accounting. */
static int manager_valid(const struct pros_wm *wm)
{
    uint64_t surface_total = 0u;
    uint64_t max_id = 0u;
    uint64_t seen_slots = 0u;

    if (!wm || !wm->width || !wm->height ||
        wm->width > PROS_DESKTOP_MAX_DIMENSION ||
        wm->height > PROS_DESKTOP_MAX_DIMENSION ||
        (uint64_t)wm->width * wm->height > PROS_WM_MAX_FRAME_PIXELS ||
        wm->count > PROS_WM_MAX_WINDOWS || wm->next_id == 0u ||
        wm->pointer_x < 0 || wm->pointer_y < 0 ||
        (uint32_t)wm->pointer_x >= wm->width ||
        (uint32_t)wm->pointer_y >= wm->height)
        return 0;

    for (uint32_t i = 0; i < wm->count; ++i) {
        uint32_t slot = wm->order[i];
        const struct pros_wm_window *w;
        uint64_t area;

        if (slot >= PROS_WM_MAX_WINDOWS || (seen_slots & (UINT64_C(1) << slot)))
            return 0;
        seen_slots |= UINT64_C(1) << slot;
        w = &wm->slot[slot];
        if (!w->id || !w->client || w->id >= wm->next_id ||
            !pros_desktop_rect_valid(&w->bounds))
            return 0;
        for (uint32_t j = 0; j < i; ++j)
            if (wm->slot[wm->order[j]].id == w->id) return 0;
        if (w->id > max_id) max_id = w->id;

        area = rect_pixels(&w->bounds);
        if (area > PROS_WM_MAX_WINDOW_SURFACE_PIXELS ||
            (w->pixels == 0 && w->surface_pixels != 0u) ||
            (w->pixels != 0 && w->surface_pixels != area))
            return 0;
        if (w->surface_pixels > PROS_WM_MAX_TOTAL_SURFACE_PIXELS - surface_total)
            return 0;
        surface_total += w->surface_pixels;
    }
    if (surface_total != wm->surface_pixels ||
        surface_total > PROS_WM_MAX_TOTAL_SURFACE_PIXELS ||
        (max_id != 0u && wm->next_id <= max_id))
        return 0;

    /* Every unused slot must be clean; create() relies on finding one. */
    for (uint32_t slot = 0; slot < PROS_WM_MAX_WINDOWS; ++slot) {
        if ((seen_slots & (UINT64_C(1) << slot)) == 0u &&
            (wm->slot[slot].id != 0u || wm->slot[slot].client != 0u ||
             wm->slot[slot].pixels != 0 || wm->slot[slot].surface_pixels != 0u))
            return 0;
    }

    /* Enforce the per-client aggregate even when inspecting existing state. */
    for (uint32_t i = 0; i < wm->count; ++i) {
        const struct pros_wm_window *w = &wm->slot[wm->order[i]];
        uint64_t client_total = 0u;
        for (uint32_t j = 0; j < wm->count; ++j) {
            const struct pros_wm_window *other = &wm->slot[wm->order[jt];
            if (other->client == w->client) {
                if (other->surface_pixels >
                    PROS_WM_MAX_CLIENT_SURFACE_PIXELS - client_total)
                    return 0;
                client_total += other->surface_pixels;
            }
        }
    }
    if ((wm->focus != 0u && find(wm, wm->focus) < 0) ||
        (wm->grab != 0u && find(wm, wm->grab) < 0))
        return 0;
    return 1;
}

static void raise_window(struct pros_wm *wm, uint32_t at)
{
    uint8_t s = wm->order[at];
    for (; at + 1u < wm->count; ++at) wm->order[at] = wm->order[at + 1u];
    wm->order[at] = s;
    wm->focus = wm->slot[s].id;
}

static void detach_surface(struct pros_wm *wm, struct pros_wm_window *w)
{
    if (w->surface_pixels <= wm->surface_pixels)
        wm->surface_pixels -= w->surface_pixels;
    else
        wm->surface_pixels = 0u; /* fail closed if internal accounting is corrupt */
    w->surface_pixels = 0u;
    w->pixels = 0;
}

static void remove_at(struct pros_wm *wm, uint32_t at)
{
    struct pros_wm_window *w = &wm->slot[wm->order[at]];
    if (wm->grab == w->id) wm->grab = 0u;
    /* Focus is never handed on silently: keys must not reach another app. */
    if (wm->focus == w->id) wm->focus = 0u;
    detach_surface(wm, w);
    w->id = 0u;
    w->client = 0u;
    w->bounds = (struct pros_desktop_rect){0};
    for (; at + 1u < wm->count; ++at) wm->order[at] = wm->order[at + 1u];
    --wm->count;
}

int pros_wm_init(struct pros_wm *wm, uint32_t width, uint32_t height)
{
    if (!wm || !width || !height || width > PROS_DESKTOP_MAX_DIMENSION ||
        height > PROS_DESKTOP_MAX_DIMENSION)
        return PROS_WM_EINVAL;
    if ((uint64_t)width * height > PROS_WM_MAX_FRAME_PIXELS)
        return PROS_WM_ENOSPC;

    for (uint32_t i = 0; i < PROS_WM_MAX_WINDOWS; ++i) {
        wm->slot[i] = (struct pros_wm_window){0};
        wm->order[i] = 0u;
    }
    wm->count = 0u;
    wm->width = width;
    wm->height = height;
    wm->pointer_x = wm->pointer_y = 0;
    wm->next_id = 1u;
    wm->focus = wm->grab = 0u;
    wm->surface_pixels = 0u;
    return PROS_WM_OK;
}

static int create(struct pros_wm *wm, uint64_t client,
                  const struct pros_desktop_rect *bounds, uint64_t *created)
{
    uint32_t mine = 0u, s = 0u;
    if (rect_pixels(bounds) > PROS_WM_MAX_WINDOW_SURFACE_PIXELS)
        return PROS_WM_ENOSPC;
    for (uint32_t i = 0; i < wm->count; ++i)
        mine += wm->slot[wm->order[i]].client == client;
    if (mine >= PROS_WM_MAX_PER_CLIENT || wm->count >= PROS_WM_MAX_WINDOWS ||
        wm->next_id == UINT64_MAX)
        return PROS_WM_ENOSPC;
    while (s < PROS_WM_MAX_WINDOWS && wm->slot[s].id != 0u) ++s;
    if (s >= PROS_WM_MAX_WINDOWS) return PROS_WM_ENOSPC;
    wm->slot[s].id = wm->next_id++;
    wm->slot[s].client = client;
    wm->slot[s].bounds = *bounds;
    wm->slot[s].pixels = 0;
    wm->slot[s].surface_pixels = 0u;
    /* A new window goes on top but does not steal keyboard focus. */
    wm->order[wm->count++] = (uint8_t)s;
    *created = wm->slot[s].id;
    return PROS_WM_OK;
}

int pros_wm_request(struct pros_wm *wm, uint64_t client,
                    const struct pros_desktop_window_request *request,
                    uint64_t received_bytes, uint64_t *created_id)
{
    if (created_id) *created_id = 0u;
    if (!manager_valid(wm) || !client ||
        !pros_desktop_window_request_valid(request, received_bytes))
        return PROS_WM_EINVAL;
    if (request->header.type == PROS_DESKTOP_MSG_WINDOW_CREATE)
        return created_id ? create(wm, client, &request->bounds, created_id)
                          : PROS_WM_EINVAL;

    int at = find(wm, request->window_id);
    /* Same answer for "missing" and "not yours": no id probing. */
    if (at < 0 || wm->slot[wm->order[at]].client != client)
        return PROS_WM_EPERM;
    struct pros_wm_window *w = &wm->slot[wm->order[at]];
    struct pros_desktop_rect next = w->bounds;

    switch (request->header.type) {
    case PROS_DESKTOP_MSG_WINDOW_DESTROY:
        remove_at(wm, (uint32_t)at);
        return PROS_WM_OK;
    case PROS_DESKTOP_MSG_WINDOW_MOVE:
        next.x = request->bounds.x;
        next.y = request->bounds.y;
        break;
    case PROS_DESKTOP_MSG_WINDOW_RESIZE:
        next.width = request->bounds.width;
        next.height = request->bounds.height;
        if (rect_pixels(&next) > PROS_WM_MAX_WINDOW_SURFACE_PIXELS)
            return PROS_WM_ENOSPC;
        break;
    case PROS_DESKTOP_MSG_WINDOW_FOCUS: {
        /* An app may move focus among its own windows only while it owns focus. */
        int focused = find(wm, wm->focus);
        if (focused < 0 || wm->slot[wm->order[focused]].client != client)
            return PROS_WM_EPERM;
        raise_window(wm, (uint32_t)at);
        return PROS_WM_OK;
    }
    default:
        return PROS_WM_EINVAL;
    }
    if (!pros_desktop_rect_valid(&next)) return PROS_WM_EINVAL;
    if (next.ýÝ¥Ñ ôÜ´ù½Õ¹Ì¹Ý¥Ñ ñð¹áÐ¹¡¥¡ÐôÜ´ù½Õ¹Ì¹¡¥¡Ð¤(Ñ¡}ÍÕÉ¡Ý´°Ü¤ì(Ü´ù½Õ¹Ìô¹áÐì(ÉÑÕÉ¸AI=M}]5}=,ì)ô()¥¹ÐÁÉ½Í}Ýµ}ÑÑ¡}ÍÕÉ¡ÍÑÉÕÐÁÉ½Í}Ý´©Ý´°Õ¥¹ÐØÑ}Ð±¥¹Ð°Õ¥¹ÐØÑ}Ð¥°(½¹ÍÐÕ¥¹ÐÌÉ}Ð©Á¥á±Ì°Õ¥¹ÐØÑ}ÐÁ¥á±}½Õ¹Ð¤)ì(¥ µ¹É}Ù±¥¡Ý´¤ñð±¥¹ÐñðÁ¥á±Ì¤(ÉÑÕÉ¸AI=M}]5}%9Y0ì(¥¹ÐÐô¥¹¡Ý´°¥¤ì(¥¡ÐðÀñðÝ´´ùÍ±½ÑmÝ´´ù½ÉÉmÑut¹±¥¹Ðô±¥¹Ð¤(ÉÑÕÉ¸AI=M}]5}AI4ì(ÍÑÉÕÐÁÉ½Í}Ýµ}Ý¥¹½Ü©ÜôÝ´´ùÍ±½ÑmÝ´´ù½ÉÉmÑutì(Õ¥¹ÐØÑ}ÐÉÅÕ¥ÉôÉÑ}Á¥á±Ì Ü´ù½Õ¹Ì¤ì(Õ¥¹ÐØÑ}Ð±¥¹Ñ}ÕÍôÁÔì((¥¡Á¥á±}½Õ¹ÐôÉÅÕ¥É¤ÉÑÕÉ¸AI=M}]5}%9Y0ì(¥¡Á¥á±}½Õ¹ÐøAI=M}]5}5a}]%9=]}MUI}A%a1L¤(ÉÑÕÉ¸AI=M}]5}9=MAì(¥¡Ü´ùÁ¥á±ÌôôÁ¥á±Ì¤ÉÑÕÉ¸AI=M}]5}=,ì(½È¡Õ¥¹ÐÌÉ}Ð¤ôÀì¤ðÝ´´ù½Õ¹Ðì¬­¤¤ì(½¹ÍÐÍÑÉÕÐÁÉ½Í}Ýµ}Ý¥¹½Ü©½Ñ¡ÈôÝ´´ùÍ±½ÑmÝ´´ù½ÉÉm¥utì(¥¡½Ñ¡È´ù±¥¹Ðôô±¥¹Ð½Ñ¡ÈôÜ¤(±¥¹Ñ}ÕÍ¬ô½Ñ¡È´ùÍÕÉ}Á¥á±Ìì(ô(¥¡±¥¹Ñ}ÕÍøAI=M}]5}5a}1%9Q}MUI}A%a1Lñð(Á¥á±}½Õ¹ÐøAI=M}]5}5a}1%9Q}MUI}A%a1L´±¥¹Ñ}ÕÍ¤(ÉÑÕÉ¸AI=M}]5}9=MAì(¥¡Ý´´ùÍÕÉ}Á¥á±ÌðÜ´ùÍÕÉ}Á¥á±Ìñð(Ý´´ùÍÕÉ}Á¥á±Ì´Ü´ùÍÕÉ}Á¥á±Ìø(AI=M}]5}5a}Q=Q1}MUI}A%a1Lñð(Á¥á±}½Õ¹ÐøAI=M}]5}5a}Q=Q1}MUI}A%a1L´(¡Ý´´ùÍÕÉ}Á¥á±Ì´Ü´ùÍÕÉ}Á¥á±Ì¤¤(ÉÑÕÉ¸AI=M}]5}9=MAì((Ý´´ùÍÕÉ}Á¥á±ÌôÝ´´ùÍÕÉ}Á¥á±Ì´Ü´ùÍÕÉ}Á¥á±Ì¬Á¥á±}½Õ¹Ðì(Ü´ùÁ¥á±ÌôÁ¥á±Ìì(Ü´ùÍÕÉ}Á¥á±ÌôÁ¥á±}½Õ¹Ðì(ÉÑÕÉ¸AI=M}]5}=,ì)ô()Ù½¥ÁÉ½Í}Ýµ}±¥¹Ñ}½¹¡ÍÑÉÕÐÁÉ½Í}Ý´©Ý´°Õ¥¹ÐØÑ}Ð±¥¹Ð¤)ì(¥ ±¥¹Ðñðµ¹É}Ù±¥¡Ý´¤¤ÉÑÕÉ¸ì(½È¡Õ¥¹ÐÌÉ}Ð¤ôÝ´´ù½Õ¹Ðì¤´´øÁÔì¤(¥¡Ý´´ùÍ±½ÑmÝ´´ù½ÉÉm¥ut¹±¥¹Ðôô±¥¹Ð¤Éµ½Ù}Ð¡Ý´°¤¤ì)ô()ÍÑÑ¥¥¹ÐÌÉ}Ð±µÀ¡¥¹ÐØÑ}ÐØ°Õ¥¹ÐÌÉ}Ð±¥µ¥Ð¤)ì(¥¡ØðÀ¤ÉÑÕÉ¸Àì(ÉÑÕÉ¸Øøô¡¥¹ÐØÑ}Ð¥±¥µ¥Ðü¡¥¹ÐÌÉ}Ð¤¡±¥µ¥Ð´ÅÔ¤è¡¥¹ÐÌÉ}Ð¥Øì)ô()ÍÑÑ¥¥¹Ð¡¥Ð¡½¹ÍÐÍÑÉÕÐÁÉ½Í}Ý´©Ý´°¥¹ÐÌÉ}Ðà°¥¹ÐÌÉ}Ðä¤)ì(½È¡Õ¥¹ÐÌÉ}Ð¤ôÝ´´ù½Õ¹Ðì¤´´øÁÔì¤ì(½¹ÍÐÍÑÉÕÐÁÉ½Í}Í­Ñ½Á}ÉÐ©ÈôÝ´´ùÍ±½ÑmÝ´´ù½ÉÉm¥ut¹½Õ¹Ìì(¥¡àøôÈ´ùàäøôÈ´ùä¡¥¹ÐØÑ}Ð¥àð¡¥¹ÐØÑ}Ð¥È´ùà¬È´ùÝ¥Ñ (¡¥¹ÐØÑ}Ð¥äð¡¥¹ÐØÑ}Ð¥È´ùä¬È´ù¡¥¡Ð¤ÉÑÕÉ¸¡¥¹Ð¥¤ì(ô(ÉÑÕÉ¸´Äì)ô()Õ¥¹ÐØÑ}ÐÁÉ½Í}Ýµ}É½ÕÑ}¥¹ÁÕÐ¡ÍÑÉÕÐÁÉ½Í}Ý´©Ý´°(ÍÑÉÕÐÁÉ½Í}Í­Ñ½Á}¥¹ÁÕÑ}Ù¹Ð©Ù¹Ð¤)ì(¥¡Ù¹Ð¤Ù¹Ð´ùÑÉÑ}Ý¥¹½ÜôÁÔì(¥ µ¹É}Ù±¥¡Ý´¤ñðÙ¹Ðñð(ÁÉ½Í}Í­Ñ½Á}¥¹ÁÕÑ}Ù¹Ñ}Ù±¥¡Ù¹Ð°Í¥é½ ©Ù¹Ð¤¤¤(ÉÑÕÉ¸ÁÔì((¥¹ÐÐì(¥¡Ù¹Ð´ù¡È¹ÑåÁôôAI=M}M-Q=A}5M}%9AUQ}-d¤ì(Ðô¥¹¡Ý´°Ý´´ù½ÕÌ¤ì(ô±Íì(¥¹ÐÉ°ô¡Ù¹Ð´ù¥¹ÁÕÑ}±ÌAI=M}M-Q=A}%9AUQ}I1Q%Y¤ôÁÔì(¥¹ÐÉ±Íô¡Ù¹Ð´ù¥¹ÁÕÑ}±ÌAI=M}M-Q=A}%9AUQ}I1M¤ôÁÔì(Ý´´ùÁ½¥¹ÑÉ}àô±µÀ ¡¥¹ÐØÑ}Ð¥Ù¹Ð´ùà¬(¡É°üÝ´´ùÁ½¥¹ÑÉ}àèÀ¤°Ý´´ùÝ¥Ñ ¤ì(Ý´´ùÁ½¥¹ÑÉ}äô±µÀ ¡¥¹ÐØÑ}Ð¥Ù¹Ð´ùä¬(¡É°üÝ´´ùÁ½¥¹ÑÉ}äèÀ¤°Ý´´ù¡¥¡Ð¤ì((¼¨É±ÍÝ¥Ñ¡½ÕÐµÑ¡¥¹Ñ¥ÙÉ¥Ì¹ÙÈÉ½ÕÑä¥ÐµÑÍÐ¸¨¼(ÐôÉ±ÍÝ´´ùÉôôÁÔü´Äè(¡Ý´´ùÉü¥¹¡Ý´°Ý´´ùÉ¤(è¡¥Ð¡Ý´°Ý´´ùÁ½¥¹ÑÉ}à°Ý´´ùÁ½¥¹ÑÉ}ä¤¤ì(¥¡Ù¹Ð´ù¥¹ÁÕÑ}±ÌAI=M}M-Q=A}%9AUQ}AIML¤ì(¥¡ÐðÀ¤ì(Ý´´ù½ÕÌôÁÔì(ô±Í¥ Ý´´ùÉ¤ì(Ý´´ùÉôÝ´´ùÍ±½ÑmÝ´´ù½ÉÉmÑut¹¥ì(É¥Í}Ý¥¹½Ü¡Ý´°¡Õ¥¹ÐÌÉ}Ð¥Ð¤ì(Ðô¡¥¹Ð¥Ý´´ù½Õ¹Ð´Äì(ô(ô(¥¡É±ÍÝ´´ùÉôÁÔ¤Ý´´ùÉôÁÔì(ô(¥¡ÐðÀ¤ÉÑÕÉ¸ÁÔì((½¹ÍÐÍÑÉÕÐÁÉ½Í}Ýµ}Ý¥¹½Ü©ÜôÝ´´ùÍ±½ÑmÝ´´ù½ÉÉmÑutì(Ù¹Ð´ùÑÉÑ}Ý¥¹½ÜôÜ´ù¥ì(¥¡Ù¹Ð´ù¡È¹ÑåÁôôAI=M}M-Q=A}5M}%9AUQ}A=%9QH¤ì(¼¨¥¹ÐØÐ¥ÉÍÐèÉÝ¥¹½ÜµäÈÉ½´Ñ¡Á½¥¹ÑÈ¸¨¼(¥¹ÐØÑ}Ð±àô¡¥¹ÐØÑ}Ð¥Ý´´ùÁ½¥¹ÑÉ}à´Ü´ù½Õ¹Ì¹àì(¥¹ÐØÑ}Ð±äô¡¥¹ÐØÑ}Ð¥Ý´´ùÁ½¥¹ÑÉ}ä´Ü´ù½Õ¹Ì¹äì(Ù¹Ð´ùàô±àø%9PÌÉ}5`ü%9PÌÉ}5`è¡¥¹ÐÌÉ}Ð¥±àì(Ù¹Ð´ùäô±äø%9PÌÉ}5`ü%9PÌÉ}5`è¡¥¹ÐÌÉ}Ð¥±äì(Ù¹Ð´ù¥¹ÁÕÑ}±Ìôø¡Õ¥¹ÐÌÉ}Ð¥AI=M}M-Q=A}%9AUQ}I1Q%Yì(ô(ÉÑÕÉ¸Ü´ù±¥¹Ðì)ô()¥¹ÐÁÉ½Í}Ýµ}½µÁ½Í¡½¹ÍÐÍÑÉÕÐÁÉ½Í}Ý´©Ý´°Õ¥¹ÐÌÉ}Ð©Éµ°(Õ¥¹ÐØÑ}ÐÁ¥á±}½Õ¹Ð°Õ¥¹ÐÌÉ}Ð­É½Õ¹¤)ì(¥ µ¹É}Ù±¥¡Ý´¤ñðÉµñð(Á¥á±}½Õ¹Ðð¡Õ¥¹ÐØÑ}Ð¥Ý´´ùÝ¥Ñ ¨Ý´´ù¡¥¡Ð¤(ÉÑÕÉ¸AI=M}]5}%9Y0ì(½È¡Õ¥¹ÐØÑ}Ð¤ôÀì¤ð¡Õ¥¹ÐØÑ}Ð¥Ý´´ùÝ¥Ñ ¨Ý´´ù¡¥¡Ðì¬­¤¤(Éµm¥tô­É½Õ¹ì(½È¡Õ¥¹ÐÌÉ}Ð¤ôÀì¤ðÝ´´ù½Õ¹Ðì¬­¤¤ì(½¹ÍÐÍÑÉÕÐÁÉ½Í}Ýµ}Ý¥¹½Ü©ÜôÝ´´ùÍ±½ÑmÝ´´ù½ÉÉm¥utì(¥ Ü´ùÁ¥á±Ì¤½¹Ñ¥¹Õì(¥¹ÐØÑ}Ð±ÐôÜ´ù½Õ¹Ì¹à°Ñ½ÀôÜ´ù½Õ¹Ì¹äì(¥¹ÐØÑ}ÐàÀô±ÐøÀü±ÐèÀ°äÀôÑ½ÀøÀüÑ½ÀèÀì(¥¹ÐØÑ}ÐàÄô±Ð¬Ü´ù½Õ¹Ì¹Ý¥Ñ °äÄôÑ½À¬Ü´ù½Õ¹Ì¹¡¥¡Ðì(¥¡àÄøÝ´´ùÝ¥Ñ ¤àÄôÝ´´ùÝ¥Ñ ì(¥¡äÄøÝ´´ù¡¥¡Ð¤äÄôÝ´´ù¡¥¡Ðì(½È¡¥¹ÐØÑ}ÐäôäÀìäðäÄì¬­ä¤(½È¡¥¹ÐØÑ}ÐàôàÀìàðàÄì¬­à¤(Éµl¡Õ¥¹ÐØÑ}Ð¥ä¨Ý´´ùÝ¥Ñ ¬¡Õ¥¹ÐØÑ}Ð¥átô(Ü´ùÁ¥á±Íl¡Õ¥¹ÐØÑ}Ð¤¡ä´Ñ½À¤¨Ü´ù½Õ¹Ì¹Ý¥Ñ ¬(¡Õ¥¹ÐØÑ}Ð¤¡à´±Ð¥tì(ô(ÉÑÕÉ¸AI=M}]5}=,ì)ôÿÿÿ