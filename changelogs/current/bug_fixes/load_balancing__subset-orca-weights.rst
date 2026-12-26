Fixed ORCA load reporting when the subset load balancer uses client-side weighted round robin,
directly or through weighted round robin locality. Endpoints without a valid ORCA weight now
use the median valid weight within their subset and priority, or 1 if none are valid.
