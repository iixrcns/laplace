-- Threshold partition selection needs δ > 0 (SPEC §7.5). Default δ = 1e-7 = 100000 pico.
ALTER TABLE "policy" ALTER COLUMN "default_delta_pico" SET DEFAULT 100000;
UPDATE "policy" SET "default_delta_pico" = 100000 WHERE "default_delta_pico" = 0;
