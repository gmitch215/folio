import datetime

from faker import Faker

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'people', 'text', 'internet', 'locales']


def phase_gen():
	global FK, OPS
	Faker.seed(1234)
	FK = Faker('en_US')
	OPS += 1


def phase_people():
	global OPS
	rows = [[FK.name(), FK.address().replace('\n', ', '), FK.phone_number(), FK.job(), FK.company(), FK.ssn()] for _ in range(P['n'])]
	RESULT['people'] = [len(rows), H(json.dumps(rows))]
	OPS += len(rows)


def phase_text():
	global OPS
	t = [FK.text(max_nb_chars=200) for _ in range(P['n'])]
	RESULT['text'] = H('\n'.join(t))
	s = [FK.sentence(nb_words=8) for _ in range(P['n'])]
	RESULT['sentences'] = H('\n'.join(s))
	OPS += len(t) * 2


def phase_internet():
	global OPS
	rows = [[FK.email(), FK.user_name(), FK.url(), FK.ipv4(), FK.uuid4(), FK.color_name(), FK.credit_card_number()] for _ in range(P['n'])]
	RESULT['internet'] = H(json.dumps(rows))
	d0, d1 = datetime.datetime(2000, 1, 1), datetime.datetime(2020, 1, 1)
	dates = [FK.date_time_between_dates(datetime_start=d0, datetime_end=d1).isoformat() for _ in range(P['n'])]
	RESULT['dates'] = H('\n'.join(dates))
	OPS += len(rows)


def phase_locales():
	global OPS
	out = []
	for loc in ('de_DE', 'fr_FR', 'ja_JP', 'es_ES', 'ru_RU'):
		f = Faker(loc)
		f.seed_instance(77)
		out.append([loc] + [f.name() for _ in range(P['n'] // 10)] + [f.city() for _ in range(P['n'] // 10)])
	RESULT['locales'] = H(json.dumps(out, ensure_ascii=True))
	OPS += len(out)
