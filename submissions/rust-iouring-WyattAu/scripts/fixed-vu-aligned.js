// fixed-vu-aligned.js — aligned 1:1 with arjay's bench/load.js model:
// one VU = one user with its own token; feed → think 3-7 → GET a post
// FROM THE FEED → think 3-8 → 15% like it, 2% write a post → idle 5-15.
// The verification script for the rig (the measurement validity:
// the page-access pattern matches the ladder's).
import http from 'k6/http';
import { check, sleep } from 'k6';
import { SharedArray } from 'k6/data';

const BASE_URL = __ENV.BASE_URL || 'http://192.168.0.180:8080';
const VUS = parseInt(__ENV.VUS || '16000');
const DURATION = __ENV.DUR || '120s';
const LIKE_PROB = 0.15;
const POST_PROB = 0.02;
const tokens = new SharedArray('tokens', () =>
  JSON.parse(open(__ENV.TOKENS || '/home/wyatt/calib/tokens.json')),
);

export const options = {
  scenarios: {
    users: {
      executor: 'constant-vus',
      vus: VUS,
      duration: DURATION,
    },
  },
  thresholds: {
    http_req_duration: ['p(95)<500', 'p(99)<1000'],
    http_req_failed: ['rate<0.01'],
  },
  discardResponseBodies: false,
};

const between = (lo, hi) => lo + Math.random() * (hi - lo);

export default function () {
  const user = tokens[(__VU - 1) % tokens.length];
  const auth = {
    headers: { Authorization: `Bearer ${user.token}`, 'Content-Type': 'application/json' },
  };
  if (__ITER === 0) sleep(between(0, 5)); // spread out VUs that start in the same tick

  const feed = http.get(`${BASE_URL}/feed`, { tags: { name: 'GET /feed' } });
  if (!check(feed, { 'feed 200': (r) => r.status === 200 })) {
    sleep(between(3, 7));
    return;
  }
  const posts = feed.json('posts');
  const post = posts[Math.floor(Math.random() * posts.length)];
  sleep(between(3, 7));

  check(
    http.get(`${BASE_URL}/posts/${post.id}`, { tags: { name: 'GET /posts/:id' } }),
    { 'post 200': (r) => r.status === 200 },
  );
  sleep(between(3, 8));

  if (Math.random() < LIKE_PROB) {
    const r = http.post(`${BASE_URL}/posts/${post.id}/like`, null, {
      ...auth,
      tags: { name: 'POST /posts/:id/like' },
    });
    check(r, { 'like 200/201': (r) => r.status === 200 || r.status === 201 });
  }
  if (Math.random() < POST_PROB) {
    const body = JSON.stringify({
      body: `${user.username} says hi at ${new Date().toISOString()} (VU ${__VU}, iter ${__ITER})`,
    });
    check(
      http.post(`${BASE_URL}/posts`, body, { ...auth, tags: { name: 'POST /posts' } }),
      { 'create 201': (r) => r.status === 201 },
    );
  }
  sleep(between(5, 15));
}
