// ==UserScript==
// @name         CBIN 观看数据采集（B站 + 知乎）
// @namespace    http://tampermonkey.net/
// @version      4.2
// @description  B站视频与知乎内容观看时长采集（B站→5000，知乎→5001）
// @match        https://www.bilibili.com/video/*
// @match        https://www.zhihu.com/*
// @match        https://zhuanlan.zhihu.com/*
// @grant        GM_xmlhttpRequest
// @connect      127.0.0.1
// ==/UserScript==


(function () {
    'use strict';

    const IS_BILI = /(^|\.)bilibili\.com$/.test(location.hostname);
    const API_BASE = IS_BILI ? 'http://127.0.0.1:5000' : 'http://127.0.0.1:5001';

    function report(payload, tag) {
        GM_xmlhttpRequest({
            method: 'POST',
            url: `${API_BASE}/save`,
            headers: { 'Content-Type': 'application/json' },
            data: JSON.stringify(payload),
            onload: function () {
                console.log(`[${tag}] 已上报`);
            },
            onerror: function () {
                console.warn(`[${tag}] 发送失败`);
            }
        });
    }

    if (IS_BILI) {
        (function () {
            let currentBvid = null;
            let lastTickTime = 0;
            let videoElement = null;
            let metadataNotBefore = 0;

            function getBvidFromUrl() {
                const match = location.pathname.match(/\/video\/(BV\w+)/);
                return match ? match[1] : null;
            }

            function readVideoMetadata() {
                const initialState = window.__INITIAL_STATE__ || {};
                const videoData = initialState.videoData || {};
                const titleElement = document.querySelector('.video-title');
                const metaTitle = document.querySelector('meta[property="og:title"]');
                const title = [
                    titleElement ? titleElement.textContent : '',
                    document.querySelector('h1[title]')?.getAttribute('title'),
                    metaTitle ? metaTitle.content : '',
                    videoData.title,
                    document.title.replace(/\s*[_-]\s*哔哩哔哩.*$/i, '')
                ].find(value => typeof value === 'string' && value.trim())?.trim() || '';

                const domTags = Array.from(document.querySelectorAll(
                    '#v_tag .tag-link, #v_tag .tag, .video-tag-container .tag-link, .video-tag-container .tag, .video-tag-list .tag-link, .tag-area .tag-link'
                )).map(element => element.textContent.trim()).filter(Boolean);
                const rawTags = Array.isArray(initialState.tags)
                    ? initialState.tags
                    : Array.isArray(videoData.tags) ? videoData.tags : [];
                const stateTags = rawTags.map(tag => {
                    if (typeof tag === 'string') return tag.trim();
                    if (tag && typeof tag === 'object') return String(tag.tag_name || tag.name || '').trim();
                    return '';
                }).filter(Boolean);
                const tags = Array.from(new Set(domTags.length ? domTags : stateTags));

                const mediaDuration = videoElement ? videoElement.duration : NaN;
                const metadataDuration = Number(videoData.duration);
                const videoDurationSeconds = Number.isFinite(mediaDuration) && mediaDuration > 0
                    ? mediaDuration
                    : metadataDuration;

                return { title, tags, videoDurationSeconds };
            }

            // 从页面 DOM 读取点赞/投币/收藏/点踩/关注状态
            function readDomRelation() {
                function isOn(selector) {
                    const el = document.querySelector(selector);
                    if (!el) return null;
                    return el.classList.contains('on');
                }
                function isFollowing() {
                    const el = document.querySelector('.follow-btn');
                    if (!el) return null;
                    return !el.classList.contains('not-follow');
                }
                return {
                    liked: isOn('.video-like'),
                    coin: isOn('.video-coin'),
                    fav: isOn('.video-fav'),
                    disliked: isOn('.video-dislike'),
                    attention: isFollowing()
                };
            }

            function saveRecord(bvid, durationSeconds) {
                if (!bvid || durationSeconds <= 0) return;
                const rel = readDomRelation();
                const metadata = Date.now() >= metadataNotBefore ? readVideoMetadata() : null;
                const payload = {
                    bvid: bvid,
                    duration: durationSeconds,
                    liked: rel.liked,
                    coin: rel.coin,
                    fav: rel.fav,
                    disliked: rel.disliked,
                    attention: rel.attention
                };
                if (metadata && metadata.title) payload.title = metadata.title;
                if (metadata && metadata.tags.length) payload.tags = metadata.tags.join(', ');
                if (metadata && Number.isFinite(metadata.videoDurationSeconds) && metadata.videoDurationSeconds > 0) {
                    payload.video_duration_seconds = metadata.videoDurationSeconds;
                }
                report(payload, 'B站采集');
            }

            // 把「上次上报到此刻」的时长增量写给后端（后端按相邻同类项累加）。
            // force=true 用于暂停/结束/离开时，把最后一段强制写掉。
            function tick(force) {
                const video = videoElement;
                if (!currentBvid || !video) return;
                if (!force && video.paused) return;
                const now = Date.now();
                const delta = (now - lastTickTime) / 1000;
                if (delta <= 0) return;
                lastTickTime = now;
                saveRecord(currentBvid, delta);
            }

            function switchTo(newBvid) {
                if (!newBvid || newBvid === currentBvid) return;

                tick();   // 先把上一个视频的尾段时长写掉

                currentBvid = newBvid;
                lastTickTime = Date.now();
                metadataNotBefore = lastTickTime + 1500;
                console.log('[B站采集] 切换到:', newBvid);
            }

            function bindVideoEvents() {
                const video = document.querySelector('video');
                if (!video || video === videoElement) return;

                videoElement = video;
                video.addEventListener('play', function () {
                    lastTickTime = Date.now();   // 恢复播放，从此刻重新计时
                });
                video.addEventListener('pause', function () { tick(true); });
                video.addEventListener('ended', function () { tick(true); });
            }

            window.addEventListener('beforeunload', function () { tick(true); });

            // 立即抓取 bvid，通过闭包传入，避免延迟期间 URL 再次变化
            let lastUrl = location.href;
            new MutationObserver(function () {
                if (location.href !== lastUrl) {
                    lastUrl = location.href;
                    const capturedBvid = getBvidFromUrl();
                    setTimeout(function () {
                        switchTo(capturedBvid);
                        bindVideoEvents();
                    }, 200);
                }
            }).observe(document, { subtree: true, childList: true });

            setTimeout(function () {
                switchTo(getBvidFromUrl());
                bindVideoEvents();
            }, 300);

            setInterval(bindVideoEvents, 1000);
            setInterval(tick, 1000);
        })();
    } else {
        (function () {
            let currentId = null;
            let lastTickTime = Date.now();

            // 从 URL 提取内容标识（问题/回答/文章/想法）
            function getIdFromUrl() {
                const p = location.pathname;
                let m;
                if ((m = p.match(/\/question\/(\d+)\/answer\/(\d+)/))) return `question/${m[1]}/answer/${m[2]}`;
                if ((m = p.match(/\/question\/(\d+)/))) return `question/${m[1]}`;
                if ((m = p.match(/\/p\/(\d+)/))) return `p/${m[1]}`;
                if ((m = p.match(/\/pin\/(\d+)/))) return `pin/${m[1]}`;
                return null;
            }

            // 标题：优先正文标题，退回页面 title
            function readTitle() {
                const el = document.querySelector(
                    'h1.QuestionHeader-title, .QuestionHeader-title, .Post-Title, article h1'
                );
                return el ? el.textContent.trim() : (document.title || '');
            }

            // 话题标签（知乎 DOM 结构可能随改版变化，选择器需实测确认）
            function readTopics() {
                const nodes = document.querySelectorAll(
                    '.QuestionHeader-topics .Tag-content, .QuestionHeader-topics .Popover, .Post-Topic .Tag-content'
                );
                return Array.from(nodes).map(n => n.textContent.trim()).filter(Boolean);
            }

            // 赞同状态：已赞同 = 赞同按钮带 is-active 类
            function readAgree() {
                const btn = document.querySelector('.VoteButton');
                return btn ? btn.classList.contains('is-active') : null;
            }

            function saveRecord(id, durationSeconds) {
                if (!id || durationSeconds <= 0) return;
                report({
                    zhihu_id: id,
                    title: readTitle(),
                    topics: readTopics(),
                    duration: durationSeconds,
                    agree: readAgree()
                }, '知乎采集');
            }

            // 页面可见即计时：不可见时不累加，且重置计时基准
            function tick() {
                const now = Date.now();
                const delta = (now - lastTickTime) / 1000;
                lastTickTime = now;
                if (!currentId) return;
                if (document.visibilityState !== 'visible') return;
                if (delta <= 0 || delta > 10) return;   // 异常跳变丢弃
                saveRecord(currentId, delta);
            }

            function switchTo(newId) {
                if (!newId || newId === currentId) return;
                currentId = newId;
                lastTickTime = Date.now();
                console.log('[知乎采集] 切换到:', newId);
            }

            // SPA：监听 URL 变化
            let lastUrl = location.href;
            new MutationObserver(function () {
                if (location.href !== lastUrl) {
                    lastUrl = location.href;
                    const captured = getIdFromUrl();   // 立即抓，避免延迟期间 URL 再变
                    setTimeout(function () { switchTo(captured); }, 300);
                }
            }).observe(document, { subtree: true, childList: true });

            setTimeout(function () { switchTo(getIdFromUrl()); }, 300);

            setInterval(tick, 1000);
        })();
    }
})();