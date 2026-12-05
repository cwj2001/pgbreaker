CREATE EXTENSION pgbreaker;

CREATE ROLE app_user LOGIN PASSWORD 'app_pass';

CREATE TABLE orders (
    id     integer PRIMARY KEY,
    amount numeric(10, 2) NOT NULL
);

INSERT INTO orders (id, amount)
SELECT g, (g * 1.25)::numeric(10, 2)
FROM generate_series(1, 1000) AS g;

GRANT SELECT ON orders TO app_user;
